#include "Application.h"
#include <algorithm>
#include <cinttypes>
#include <cmath>
#include <condition_variable>
#include <fstream>
#include <thread>
#include <atomic>
#include <set>

#include <GLFW/glfw3.h>
#include "imgui/imgui_internal.h"
#include "nativefiledialog-extended/src/include/nfd.h"

#include "editor/factory_planner/FactoryNodeEditor.h"
#include "editor/Theme.h"
#include "editor/widgets/VectorIcons.h"
#include "common/FilesystemUtils.h"
#include "common/NumberFormat.h"
#include "core/data/GameDataManager.h"
#include "core/data/GameDataScanner.h"
#include "core/graph/ProjectMigrator.h"
#include "core/graph/ScopedTotals.h"
#include "services/FontRegistry.h"
#include "services/IconCache.h"
#include "services/GameDataCache.h"
#include "services/NotificationManager.h"
#include "services/ProjectIo.h"
#include "services/SettingsManager.h"
#include "services/RecentFiles.h"
#include "services/SessionManager.h"

namespace {

std::vector<std::string> getParentComponents(const std::filesystem::path& p) {
    std::vector<std::string> comps;
    std::filesystem::path cur = p.lexically_normal().parent_path();
    while (cur.has_filename() && cur != cur.parent_path()) {
        std::string fn = cur.filename().generic_string();
        if (!fn.empty()) {
            comps.push_back(fn);
        }
        cur = cur.parent_path();
    }
    return comps;
}

std::string getDisambiguatedPathSuffix(const std::filesystem::path& target,
                                      const std::vector<std::filesystem::path>& collidingPaths) {
    if (target.empty() || !target.has_parent_path()) {
        return "";
    }

    auto targetComps = getParentComponents(target);
    if (targetComps.empty()) {
        return target.parent_path().filename().generic_string();
    }

    size_t maxDepthNeeded = 1;

    for (const auto& other : collidingPaths) {
        if (other.empty() || other == target) {
            continue;
        }
        auto otherComps = getParentComponents(other);
        size_t depth = 0;
        while (depth < targetComps.size() && depth < otherComps.size()) {
            if (targetComps[depth] != otherComps[depth]) {
                break;
            }
            depth++;
        }
        size_t needed = depth + 1;
        if (needed > maxDepthNeeded) {
            maxDepthNeeded = needed;
        }
    }

    maxDepthNeeded = std::min(maxDepthNeeded, targetComps.size());

    std::string result;
    for (size_t i = maxDepthNeeded; i > 0; --i) {
        if (!result.empty()) {
            result += "/";
        }
        result += targetComps[i - 1];
    }
    return result;
}

std::atomic<bool> g_defaultAsyncLoadingEnabled{true};

std::string computeEditorWindowId(const std::filesystem::path& path,
                                  const std::string& fallbackName,
                                  uint64_t fallbackUniqueId) {
    if (!path.empty()) {
        std::error_code ec;
        auto canonicalPath = std::filesystem::weakly_canonical(path, ec);
        if (!ec && !canonicalPath.empty()) {
            return canonicalPath.string();
        }
        return path.lexically_normal().string();
    }
    return fallbackName + "_" + std::to_string(fallbackUniqueId);
}

void drawThemedProgressBar(ImDrawList* dl, ImVec2 minPos, float width, float height,
                           float progress, double timeSeconds, const theme::ThemePalette& pal) {
    if (!dl || width <= 1.0f || height <= 0.0f) return;
    const float rounding = height * 0.5f;
    const ImVec2 maxPos(minPos.x + width, minPos.y + height);
    dl->AddRectFilled(minPos, maxPos, ImGui::GetColorU32(pal.frameBg), rounding);

    const ImU32 accentCol = ImGui::GetColorU32(pal.accent);
    if (progress >= 0.0f) {
        const float clamped = std::clamp(progress, 0.0f, 1.0f);
        if (clamped > 0.0f) {
            const float fillW = std::max(height, width * clamped);
            dl->AddRectFilled(minPos, ImVec2(minPos.x + std::min(width, fillW), maxPos.y), accentCol, rounding);
        }
    } else {
        const float segW = std::max(height * 2.5f, width * 0.28f);
        const float cycle = static_cast<float>(std::fmod(timeSeconds * 0.85, 1.0));
        const float startX = minPos.x - segW + cycle * (width + segW);
        dl->PushClipRect(minPos, maxPos, true);
        dl->AddRectFilled(ImVec2(startX, minPos.y), ImVec2(startX + segW, maxPos.y), accentCol, rounding);
        dl->PopClipRect();
    }
}

} // namespace

struct Application::PendingLoadSharedState {
    std::mutex mutex;
    std::condition_variable cv;
    std::string stage = "Preparing...";
    float fraction = -1.0f;
    bool done = false;
    bool cancelled = false;
    std::string error;
    std::unique_ptr<PreparedProject> prepared;
};

struct Application::PendingProjectLoad {
    uint64_t id = 0;
    uint64_t tabOrderSeq = 0;
    std::filesystem::path projectPath;
    std::string displayName;
    std::string windowId;
    bool isNewProject = false;
    bool addToRecent = true;
    bool fromSessionRestore = false;
    bool focusOnReady = true;
    bool userCancelled = false;
    bool cancelledForShutdown = false;
    uint64_t notificationId = 0;

    std::shared_ptr<std::atomic<bool>> cancelFlag;
    std::shared_ptr<PendingLoadSharedState> shared;
    std::thread worker;
};

struct Application::MigrateAnalyzeSharedState {
    std::mutex mutex;
    std::condition_variable cv;
    std::string stage = "Preparing snapshot...";
    float fraction = -1.0f;
    bool done = false;
    bool cancelled = false;
    std::string error;
    std::shared_ptr<const LoadedPack> targetPack;
    std::optional<MigrationResult> result;
};

struct Application::MigrateAnalyzeJob {
    uint64_t id = 0;
    FactoryNodeEditor* targetEditor = nullptr;
    std::filesystem::path targetManifestPath;
    bool remapReorderedPorts = true;
    bool allowDifferentGameId = false;
    uint64_t notificationId = 0;

    std::shared_ptr<std::atomic<bool>> cancelFlag;
    std::shared_ptr<MigrateAnalyzeSharedState> shared;
    std::thread worker;
};

void Application::setDefaultAsyncLoadingEnabled(bool enabled) {
    g_defaultAsyncLoadingEnabled.store(enabled, std::memory_order_relaxed);
}

bool Application::isDefaultAsyncLoadingEnabled() {
    return g_defaultAsyncLoadingEnabled.load(std::memory_order_relaxed);
}

std::string Application::formatZoomPercentage(float viewScale) {
    const float pct = (std::isfinite(viewScale) && viewScale > 0.0f)
        ? std::max(1.0f, std::round(viewScale * 100.0f))
        : 100.0f;
    char zBuf[24];
    std::snprintf(zBuf, sizeof(zBuf), "%.0f%%", pct);
    return zBuf;
}

Application::Application() {
    m_asyncLoadingEnabled = g_defaultAsyncLoadingEnabled.load(std::memory_order_relaxed);
    m_dirDialogState = std::make_shared<DialogState>();
    m_openDialogState = std::make_shared<DialogState>();
    m_saveDialogState = std::make_shared<DialogState>();
    m_migrateCopyDialogState = std::make_shared<DialogState>();
    m_appAlive = std::make_shared<std::atomic<bool>>(true);
    FactorySolver::setErrorCallback([](const std::string& title, const std::string& message) {
        NotificationManager::instance().addNotification(title, message, NotificationType::Error);
    });

    VLOG(2) << "Application starting up.";
    SettingsManager::instance().load();
    RecentFiles::instance().load();

    // Configure IconCache before restoring session tabs (and before font-loading early returns).
    syncIconCacheWithSettings(/*forceRescan=*/true, /*invalidatePackCache=*/true);

    if (SettingsManager::instance().getSettings().restorePreviousSession) {
        restoreSession();
    }

    VLOG(2) << "Loading fonts.";
    const std::filesystem::path folderPath =
        SettingsManager::instance().getSettings().executablePath / "assets" / "fonts";
    FontRegistry::instance().loadFromFontsDirectory(
        folderPath, SettingsManager::instance().getSettings().fontName);

    const AppSettings& startupSettings = SettingsManager::instance().getSettings();
    m_currentTheme = startupSettings.themeName;
    m_currentShowGrid = startupSettings.showGrid;
    m_currentSnapToGrid = startupSettings.snapToGrid;
    m_currentGridSnapSize = startupSettings.gridSnapSize;
    m_currentSnapModifierMode = startupSettings.snapModifierMode;
    m_currentNavButtonIndex = startupSettings.navigationButtonIndex;
    m_currentFontSize = startupSettings.fontSize;
    m_currentNodeDensity = startupSettings.nodeDensity;
    m_currentLinkStyle = startupSettings.linkStyle;

    applyThemeToAllEditors();
}

Application::~Application() {
    FactorySolver::setErrorCallback(nullptr);
    if (m_appAlive) {
        *m_appAlive = false;
    }
    SettingsManager::instance().save();
    RecentFiles::instance().save();
    saveSession();
    shutdownAllAsyncWorkers();
    m_editors.clear();
    m_editorTabOrder.clear();
    IconCache::instance().shutdown();
    FontRegistry::instance().reset();
}

void Application::syncIconCacheWithSettings(bool forceRescan, bool invalidatePackCache) {
    AppSettings settings = SettingsManager::instance().getSettings();
    const bool gameDataDirChanged = (settings.gameDataPath != m_currentGameDataPath);
    const bool shouldRescan = forceRescan || gameDataDirChanged;

    if (shouldRescan) {
        if (invalidatePackCache || gameDataDirChanged) {
            GameDataCache::instance().invalidateAll();
        }
        m_currentGameDataPath = settings.gameDataPath;
        m_cachedGameDataPackages = scanForGameData(m_currentGameDataPath);

        std::error_code ec;
        if (std::filesystem::is_directory(m_currentGameDataPath, ec) &&
            (!settings.iconFallback.order.empty() || settings.iconFallback.enabled)) {
            auto reconciled = mergeIconFallbackOrder(settings.iconFallback.order, m_cachedGameDataPackages);
            if (reconciled != settings.iconFallback.order) {
                settings.iconFallback.order = std::move(reconciled);
                SettingsManager::instance().setSettings(settings);
            }
        }

        m_currentIconFallback = settings.iconFallback;
        IconCache::instance().updateSettings(m_currentIconFallback, m_cachedGameDataPackages);
    } else if (settings.iconFallback != m_currentIconFallback) {
        m_currentIconFallback = settings.iconFallback;
        IconCache::instance().updateSettings(m_currentIconFallback, m_cachedGameDataPackages);
    }
}

void Application::setDpiScale(float scale) {
    const float clamped = std::clamp(std::isfinite(scale) ? scale : 1.0f, 0.5f, 4.0f);
    if (std::abs(clamped - m_dpiScale) < 1e-3f) {
        return;
    }
    m_dpiScale = clamped;
    applyThemeToAllEditors();
}

void Application::setActiveEditor(int index) {
    if (index == m_activeEditor) {
        return;
    }
    if (m_activeEditor >= 0 && static_cast<size_t>(m_activeEditor) < m_editors.size() &&
        m_editors[static_cast<size_t>(m_activeEditor)]) {
        m_editors[static_cast<size_t>(m_activeEditor)]->commitPendingEdits();
    }
    if (index >= 0 && static_cast<size_t>(index) < m_editors.size()) {
        m_activeEditor = index;
    } else {
        m_activeEditor = -1;
    }
}

void Application::buildDefaultDockLayout(unsigned int dockspaceId, float width, float height) {
    ImGui::DockBuilderRemoveNode(dockspaceId);
    ImGui::DockBuilderAddNode(dockspaceId, ImGuiDockNodeFlags_DockSpace);
    ImGui::DockBuilderSetNodeSize(dockspaceId, ImVec2(std::max(1.0f, width), std::max(1.0f, height)));

    ImGuiID mainId = dockspaceId;
    ImGuiID rightId = 0;
    ImGui::DockBuilderSplitNode(mainId, ImGuiDir_Right, 0.22f, &rightId, &mainId);
    ImGui::DockBuilderSplitNode(rightId, ImGuiDir_Down, 0.44f, &m_dockRightBottomId, &m_dockRightTopId);
    ImGui::DockBuilderSplitNode(mainId, ImGuiDir_Left, 0.20f, &m_dockLeftId, &mainId);
    ImGui::DockBuilderSplitNode(mainId, ImGuiDir_Down, 0.24f, &m_dockBottomId, &mainId);
    m_dockCenterId = mainId;

    ImGui::DockBuilderDockWindow("Inspector###panel_inspector", m_dockRightTopId);
    ImGui::DockBuilderDockWindow("Totals & Balance###panel_totals", m_dockRightBottomId);
    ImGui::DockBuilderDockWindow("Project Globals###panel_globals", m_dockRightBottomId);
    ImGui::DockBuilderDockWindow("Graph Explorer###panel_explorer", m_dockLeftId);
    ImGui::DockBuilderDockWindow("Generator###panel_generator", m_dockLeftId);
    ImGui::DockBuilderDockWindow("Problems###panel_problems", m_dockBottomId);

    if (FactoryNodeEditor* activeEd = getActiveEditor(); activeEd && activeEd->getGraph()) {
        const auto& gd = activeEd->getGraph()->getGameData();
        for (const auto& panel : gd.panels) {
            if (isPackPanelOpen(gd.game.id, panel)) {
                const std::string winName = formatPackPanelWindowName(gd.game.id, panel);
                ImGui::DockBuilderDockWindow(winName.c_str(), m_dockRightBottomId);
            }
        }
    }

    ImGui::DockBuilderFinish(dockspaceId);
    m_dockLayoutInitialized = true;
}

bool Application::isPackPanelOpen(
    const std::string& gameId,
    const gamedata::CustomPanelDef& panel) const {
    const std::string key = formatPackPanelKey(gameId, panel.id);
    if (auto it = m_packPanelOpen.find(key); it != m_packPanelOpen.end()) {
        return it->second;
    }
    return panel.default_open;
}

void Application::setPackPanelOpen(
    const std::string& gameId,
    const std::string& panelId,
    bool open) {
    const std::string key = formatPackPanelKey(gameId, panelId);
    m_packPanelOpen[key] = open;
    if (open) {
        m_focusPackPanelKeyNextFrame = key;
    }
}

void Application::draw() {
    syncIconCacheWithSettings(/*forceRescan=*/false);
    pumpAsyncTasks();
    IconCache::instance().beginFrame(++m_frameIndex);

    const AppSettings& curSettings = SettingsManager::instance().getSettings();
    if (curSettings.themeName != m_currentTheme ||
        curSettings.showGrid != m_currentShowGrid ||
        curSettings.snapToGrid != m_currentSnapToGrid ||
        std::abs(curSettings.gridSnapSize - m_currentGridSnapSize) > 1e-3f ||
        curSettings.snapModifierMode != m_currentSnapModifierMode ||
        curSettings.navigationButtonIndex != m_currentNavButtonIndex ||
        std::abs(curSettings.fontSize - m_currentFontSize) > 1e-3f ||
        curSettings.nodeDensity != m_currentNodeDensity ||
        curSettings.linkStyle != m_currentLinkStyle) {
        VLOG(1) << "Theme, DPI, font, density, link style, snap, or grid setting changed, updating editors.";
        m_currentTheme = curSettings.themeName;
        m_currentShowGrid = curSettings.showGrid;
        m_currentSnapToGrid = curSettings.snapToGrid;
        m_currentGridSnapSize = curSettings.gridSnapSize;
        m_currentSnapModifierMode = curSettings.snapModifierMode;
        m_currentNavButtonIndex = curSettings.navigationButtonIndex;
        m_currentFontSize = curSettings.fontSize;
        m_currentNodeDensity = curSettings.nodeDensity;
        m_currentLinkStyle = curSettings.linkStyle;
        applyThemeToAllEditors();
        VLOG(1) << "Applied theme: " << m_currentTheme;
    }

    // Ensure m_activeEditor stays latched to a valid tab when editors exist.
    if (!m_editors.empty() && (m_activeEditor < 0 || static_cast<size_t>(m_activeEditor) >= m_editors.size())) {
        m_activeEditor = 0;
    } else if (m_editors.empty()) {
        m_activeEditor = -1;
    }

    // Prevent Alt key from focusing menu bar (preserve RightAlt/AltGr when typing text)
    ImGui::SetKeyOwner(ImGuiKey_LeftAlt, ImGuiKeyOwner_Any, ImGuiInputFlags_LockThisFrame);
    if (!ImGui::GetIO().WantTextInput) {
        ImGui::SetKeyOwner(ImGuiKey_RightAlt, ImGuiKeyOwner_Any, ImGuiInputFlags_LockThisFrame);
    }

    handleShortcuts();

    drawDebugWindow();
    drawMenuBar();
    drawNewProjectDialog();
    drawOpenProjectDialog();
    drawSaveAsDialog();
    pollMigrateCopySaveDialog();
    drawMigratePackModal();
    drawShortcutsModal();
    m_settingsEditor.draw();

    const float statusBarHeight = drawStatusBar();

    ImGuiViewport *viewport = ImGui::GetMainViewport();
    const ImVec2 dockWorkPos = viewport->WorkPos;
    const ImVec2 dockWorkSize(viewport->WorkSize.x, std::max(1.0f, viewport->WorkSize.y - statusBarHeight));
    ImGui::SetNextWindowPos(dockWorkPos);
    ImGui::SetNextWindowSize(dockWorkSize);
    ImGui::SetNextWindowViewport(viewport->ID);
    ImGuiWindowFlags host_flags = ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                                  ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoNavFocus |
                                  ImGuiWindowFlags_NoBackground;

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);

    ImGui::Begin("Root", nullptr, host_flags);
    ImGui::PopStyleVar(3); // Pop the style vars
    const bool dockingEnabled = (ImGui::GetIO().ConfigFlags & ImGuiConfigFlags_DockingEnable) != 0;
    ImGuiID dockspace_id = ImGui::GetID("Root");
    if (dockingEnabled) {
        const ImGuiDockNode* existingRoot = ImGui::DockBuilderGetNode(dockspace_id);
        const bool needsInitialLayout =
            !m_dockLayoutInitialized &&
            (existingRoot == nullptr || (!existingRoot->IsSplitNode() && existingRoot->Windows.Size == 0));

        if (m_resetLayoutRequested || needsInitialLayout) {
            const bool isExplicitReset = m_resetLayoutRequested;
            m_resetLayoutRequested = false;
            buildDefaultDockLayout(dockspace_id, dockWorkSize.x, dockWorkSize.y);
            if (isExplicitReset) {
                m_dockResetThisFrame = true;
            }
        }
        ImGui::DockSpace(dockspace_id, ImVec2(0, 0), ImGuiDockNodeFlags_PassthruCentralNode);
    }

    ImGuiID projectDockId = dockspace_id;
    if (dockingEnabled) {
        if (ImGuiDockNode* central = ImGui::DockBuilderGetCentralNode(dockspace_id)) {
            projectDockId = central->ID;
        } else if (m_dockCenterId != 0) {
            projectDockId = m_dockCenterId;
        }
    }

    if (shouldShowNoGameDataNotice()) {
        ImVec2 centerPos = viewport->GetWorkCenter();
        ImGui::SetNextWindowPos(centerPos, ImGuiCond_Always, ImVec2(0.5f, 0.5f));
        ImGui::SetNextWindowSize(ImVec2(520.0f, 0.0f), ImGuiCond_Always);
        ImGuiWindowFlags noticeFlags =
            ImGuiWindowFlags_NoDocking |
            ImGuiWindowFlags_NoResize |
            ImGuiWindowFlags_NoMove |
            ImGuiWindowFlags_NoCollapse |
            ImGuiWindowFlags_NoSavedSettings |
            ImGuiWindowFlags_AlwaysAutoResize;
        if (ImGui::Begin("No game data found###NoGameDataNotice", nullptr, noticeFlags)) {
            ImGui::TextWrapped("No game data found in:");
            ImGui::Spacing();
            ImGui::TextDisabled("%s", pathToUtf8(m_currentGameDataPath).c_str());
            ImGui::Spacing();
            ImGui::TextWrapped(
                "Place game-data packs in this directory, launch with --game_data_dir=<path>, "
                "or update the Game Data Path in Settings.");
            ImGui::Spacing();
            if (ImGui::Button("Open Settings")) {
                m_settingsEditor.setOpen(true);
            }
            ImGui::SameLine();
            if (ImGui::Button("Rescan")) {
                syncIconCacheWithSettings(/*forceRescan=*/true, /*invalidatePackCache=*/true);
            }
        }
        ImGui::End();
    }

    struct OrderedTab {
        uint64_t orderSeq = 0;
        bool isEditor = true;
        size_t index = 0;
    };
    std::vector<OrderedTab> orderedTabs;
    orderedTabs.reserve(m_editors.size() + m_pendingLoads.size());
    for (size_t i = 0; i < m_editors.size(); ++i) {
        if (!m_editors[i]) continue;
        uint64_t seq = 0;
        if (auto it = m_editorTabOrder.find(m_editors[i].get()); it != m_editorTabOrder.end()) {
            seq = it->second;
        } else {
            seq = m_nextTabOrderSeq++;
            m_editorTabOrder[m_editors[i].get()] = seq;
        }
        orderedTabs.push_back(OrderedTab{seq, true, i});
    }
    for (size_t i = 0; i < m_pendingLoads.size(); ++i) {
        if (!m_pendingLoads[i] || m_pendingLoads[i]->userCancelled || m_pendingLoads[i]->cancelledForShutdown) {
            continue;
        }
        orderedTabs.push_back(OrderedTab{m_pendingLoads[i]->tabOrderSeq, false, i});
    }
    std::stable_sort(orderedTabs.begin(), orderedTabs.end(),
                     [](const OrderedTab& a, const OrderedTab& b) { return a.orderSeq < b.orderSeq; });

    std::vector<int> editorsToClose;
    std::vector<uint64_t> pendingLoadsToCancel;
    for (const auto& tab : orderedTabs) {
        if (!tab.isEditor) {
            drawPendingLoadTab(*m_pendingLoads[tab.index], projectDockId, dockingEnabled, pendingLoadsToCancel);
            continue;
        }
        const int i = static_cast<int>(tab.index);
        auto &editor = m_editors[tab.index];
        if (editor) {
            bool isAwaitingClose = std::find(m_editorsToClose.begin(), m_editorsToClose.end(), editor.get()) != m_editorsToClose.end();
            editor->setAutosaveSuspended(isAwaitingClose);

            if (dockingEnabled) {
                ImGuiCond dockCond = m_dockResetThisFrame ? ImGuiCond_Always : ImGuiCond_FirstUseEver;
                ImGui::SetNextWindowDockID(projectDockId, dockCond);
            }

            if (m_focusRequested == i && !m_showUnsavedChangesDialog && !ImGui::IsPopupOpen("Unsaved Changes", ImGuiPopupFlags_AnyPopupId)) {
                ImGui::SetNextWindowFocus();
            }

            // Give each window a unique ID if you have duplicate names
            ImGui::PushStyleVar(ImGuiStyleVar_WindowMinSize, ImVec2(320, 240));
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
            bool is_open = true;
            ImGuiWindowFlags editorWindowFlags = ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse;
            if (editor->isDirty()) {
                editorWindowFlags |= ImGuiWindowFlags_UnsavedDocument;
            }

            std::string displayName = getTabTitle(i);
            std::string windowTitle = displayName;
            if (editor->isDirty()) {
                windowTitle += " *";
            }
            const std::string windowId = computeEditorWindowId(
                editor->getProjectFilePath(),
                editor->getName(),
                static_cast<uint64_t>(reinterpret_cast<uintptr_t>(editor.get())));
            windowTitle += "###" + windowId;

            const bool tabVisible = ImGui::Begin(windowTitle.c_str(), &is_open, editorWindowFlags);
            ImGui::PopStyleVar(2);
            if (ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows)) {
                setActiveEditor(i);
                m_lastFocusedPendingLoadId = 0;
            }
            if (tabVisible) {
                editor->draw();
            }
            ImGui::End();
            if (!is_open) {
                editorsToClose.push_back(i);
            }
        }
    }

    drawWorkbenchPanels();

    m_dockResetThisFrame = false;

    if (!m_firstFrame) {
        m_focusRequested = -1;
        m_focusPendingLoadId = 0;
    }

    for (uint64_t cancelId : pendingLoadsToCancel) {
        cancelPendingLoad(cancelId);
    }

    if (!editorsToClose.empty()) {
        handleCloseEditors(editorsToClose);
    }

    if (m_showFileAlreadyOpenPopup) {
        ImGui::OpenPopup("FileAlreadyOpen");
        m_showFileAlreadyOpenPopup = false; // Reset after drawing
    }

    ImVec2 center = ImGui::GetMainViewport()->GetCenter();
    ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    if (ImGui::BeginPopupModal("FileAlreadyOpen", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::Text("An editor for this file is already open.");
        if (ImGui::Button("OK")) {
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }

    if (m_showUnsavedChangesDialog) {
        ImGui::OpenPopup("Unsaved Changes", ImGuiPopupFlags_NoReopen);
    }

    center = ImGui::GetMainViewport()->GetCenter();
    ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));

    if (ImGui::BeginPopupModal("Unsaved Changes", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {

        std::string name = m_currentEditorToClose ? m_currentEditorToClose->getName() : "Unknown";
        if (m_currentEditorToClose) {
            int idx = getEditorIndex(m_currentEditorToClose);
            if (idx != -1) {
                name = getTabTitle(idx);
            }
        }
        ImGui::Text("Save changes to \"%s\"?", name.c_str());
        ImGui::Separator();

        if (m_editorsToClose.size() > 1) {
            ImGui::Checkbox("Apply to all remaining files", &m_applyToAllEditors);
            ImGui::Separator();
        }

        if (ImGui::Button("Save", ImVec2(120, 0))) {
            handleUnsavedChangesSave();
            if (m_editorsToClose.empty() || !m_showUnsavedChangesDialog) {
                ImGui::CloseCurrentPopup();
            }
        }

        ImGui::SameLine();

        if (ImGui::Button("Discard", ImVec2(120, 0))) {
            if (!m_isQuitting) {
                int idx = getEditorIndex(m_currentEditorToClose);
                if (idx != -1) closeEditor(idx);
            }

            if (m_applyToAllEditors) {
                if (!m_isQuitting) {
                    for (auto otherEditor : m_editorsToClose) {
                        if (otherEditor == m_currentEditorToClose) continue; // Skip the one we just handled
                        int edIdx = getEditorIndex(otherEditor);
                        if (edIdx != -1) closeEditor(edIdx);
                    }
                }
                m_editorsToClose.clear();
            }

            processUnsavedChangesQueue();
            if (m_editorsToClose.empty()) {
                ImGui::CloseCurrentPopup();
            }
        }

        ImGui::SameLine();

        if (ImGui::Button("Cancel", ImVec2(120, 0))) {
            m_showUnsavedChangesDialog = false;
            m_editorsToClose.clear();
            m_isQuitting = false;
            m_currentEditorToClose = nullptr;
            ImGui::CloseCurrentPopup();
        }

        ImGui::EndPopup();
    }

    NotificationManager::instance().draw(statusBarHeight, m_dpiScale, /*suppressToasts=*/m_showNotificationCenter);
    NotificationManager::instance().drawCenterPopover(
        m_showNotificationCenter, statusBarHeight, m_dpiScale, m_notificationCenterOpenedThisFrame,
        ImVec2(m_notifToggleRectMinX, m_notifToggleRectMinY),
        ImVec2(m_notifToggleRectMaxX, m_notifToggleRectMaxY));
    m_notificationCenterOpenedThisFrame = false;

    m_firstFrame = false;
    ImGui::End();
}

void Application::drawWorkbenchPanels() {
    FactoryNodeEditor* activeEd = getActiveEditor();
    const bool dockingEnabled = (ImGui::GetIO().ConfigFlags & ImGuiConfigFlags_DockingEnable) != 0;
    const ImGuiCond dockCond = m_dockResetThisFrame ? ImGuiCond_Always : ImGuiCond_FirstUseEver;

    const ImGuiWindowFlags panelFlags = ImGuiWindowFlags_NoFocusOnAppearing;

    // 1. Inspector
    if (m_showInspector) {
        if (dockingEnabled && m_dockRightTopId != 0) {
            ImGui::SetNextWindowDockID(m_dockRightTopId, dockCond);
        }
        if (m_focusInspectorPanelNextFrame) {
            ImGui::SetNextWindowFocus();
            m_focusInspectorPanelNextFrame = false;
        }
        if (ImGui::Begin("Inspector###panel_inspector", &m_showInspector, panelFlags)) {
            if (activeEd) {
                activeEd->drawInspectorPanel();
            } else {
                ImGui::TextDisabled("No active project.");
            }
        }
        ImGui::End();
    }

    // 2. Totals & Balance
    bool anyGlobalsSectionVisible = false;
    if (m_showTotals) {
        if (dockingEnabled && m_dockRightBottomId != 0) {
            ImGui::SetNextWindowDockID(m_dockRightBottomId, dockCond);
        }
        if (ImGui::Begin("Totals & Balance###panel_totals", &m_showTotals, panelFlags)) {
            if (activeEd) {
                if (activeEd->hasAnyGlobalsSectionInTotals()) {
                    anyGlobalsSectionVisible = true;
                }
                activeEd->drawTotalsPanel();
            } else {
                ImGui::TextDisabled("No active project.");
            }
        }
        ImGui::End();
    }

    // 3. Project Globals
    if (m_showGlobals) {
        if (dockingEnabled && m_dockRightBottomId != 0) {
            ImGui::SetNextWindowDockID(m_dockRightBottomId, dockCond);
        }
        if (m_focusGlobalsPanelNextFrame) {
            ImGui::SetNextWindowFocus();
            m_focusGlobalsPanelNextFrame = false;
        }
        if (ImGui::Begin("Project Globals###panel_globals", &m_showGlobals, panelFlags)) {
            anyGlobalsSectionVisible = true;
            if (activeEd) {
                activeEd->drawGlobalsPanel();
            } else {
                ImGui::TextDisabled("No active project.");
            }
        }
        ImGui::End();
    }

    // 4. Graph Explorer
    if (m_showExplorer) {
        if (dockingEnabled && m_dockLeftId != 0) {
            ImGui::SetNextWindowDockID(m_dockLeftId, dockCond);
        }
        if (m_focusExplorerSearchNextFrame) {
            ImGui::SetNextWindowFocus();
        }
        if (ImGui::Begin("Graph Explorer###panel_explorer", &m_showExplorer, panelFlags)) {
            const bool focusSearch = m_focusExplorerSearchNextFrame;
            m_focusExplorerSearchNextFrame = false;
            if (activeEd) {
                activeEd->drawGraphExplorerPanel(focusSearch);
            } else {
                ImGui::TextDisabled("No active project.");
            }
        }
        ImGui::End();
    } else {
        m_focusExplorerSearchNextFrame = false;
    }

    // 5. Problems
    if (m_showProblems) {
        if (dockingEnabled && m_dockBottomId != 0) {
            ImGui::SetNextWindowDockID(m_dockBottomId, dockCond);
        }
        if (m_focusProblemsPanelNextFrame) {
            ImGui::SetNextWindowFocus();
            m_focusProblemsPanelNextFrame = false;
        }
        if (ImGui::Begin("Problems###panel_problems", &m_showProblems, panelFlags)) {
            if (activeEd) {
                bool focusGlobals = false;
                activeEd->drawProblemsPanel(&focusGlobals);
                if (focusGlobals) {
                    m_showGlobals = true;
                    m_focusGlobalsPanelNextFrame = true;
                }
            } else {
                ImGui::TextDisabled("No active project.");
            }
        }
        ImGui::End();
    } else {
        m_focusProblemsPanelNextFrame = false;
    }

    // 6. Production Generator
    if (m_showGenerator) {
        if (dockingEnabled && m_dockLeftId != 0) {
            ImGui::SetNextWindowDockID(m_dockLeftId, dockCond);
        }
        ImGui::SetNextWindowSize(ImVec2(420.0f * m_dpiScale, 680.0f * m_dpiScale), ImGuiCond_FirstUseEver);
        if (m_focusGeneratorPanelNextFrame) {
            ImGui::SetNextWindowFocus();
            m_focusGeneratorPanelNextFrame = false;
        }
        if (ImGui::Begin("Generator###panel_generator", &m_showGenerator, panelFlags)) {
            if (activeEd) {
                activeEd->drawGeneratorPanel();
            } else {
                ImGui::TextDisabled("No active project.");
            }
        }
        ImGui::End();
    } else {
        m_focusGeneratorPanelNextFrame = false;
    }

    // 7. Standalone pack-defined dockable panels (ADD-3 §5)
    if (activeEd && activeEd->getGraph()) {
        const auto& gd = activeEd->getGraph()->getGameData();
        for (size_t pi = 0; pi < gd.panels.size(); ++pi) {
            if (!activeEd->isCustomPanelVisible(pi)) {
                continue;
            }
            const auto& panel = gd.panels[pi];
            const std::string key = formatPackPanelKey(gd.game.id, panel.id);
            auto [it, inserted] = m_packPanelOpen.emplace(key, panel.default_open);
            bool& open = it->second;
            if (!open) {
                continue;
            }
            if (dockingEnabled && m_dockRightBottomId != 0) {
                ImGui::SetNextWindowDockID(m_dockRightBottomId, dockCond);
            }
            if (m_focusPackPanelKeyNextFrame == key) {
                ImGui::SetNextWindowFocus();
                m_focusPackPanelKeyNextFrame.clear();
            }
            const std::string winName = formatPackPanelWindowName(gd.game.id, panel);
            if (ImGui::Begin(winName.c_str(), &open, panelFlags)) {
                if (activeEd->customPanelHasGlobalsSection(pi)) {
                    anyGlobalsSectionVisible = true;
                }
                activeEd->drawCustomPanel(pi);
            }
            ImGui::End();
        }
    }
    m_focusPackPanelKeyNextFrame.clear();

    if (!anyGlobalsSectionVisible && activeEd) {
        activeEd->commitActiveGlobalParamEdit();
    }
}

float Application::drawStatusBar() {
    const theme::ThemePalette& pal = theme::getActiveThemePalette();
    const ImGuiStyle& style = ImGui::GetStyle();
    const float barHeight = std::max(std::round(24.0f * m_dpiScale),
                                     ImGui::GetFontSize() + style.FramePadding.y * 1.5f);

    ImGuiViewport* viewport = ImGui::GetMainViewport();
    if (!viewport) {
        return barHeight;
    }

    const ImVec2 barPos(viewport->WorkPos.x, viewport->WorkPos.y + viewport->WorkSize.y - barHeight);
    const ImVec2 barSize(viewport->WorkSize.x, barHeight);

    ImGui::SetNextWindowPos(barPos);
    ImGui::SetNextWindowSize(barSize);
    ImGui::SetNextWindowViewport(viewport->ID);

    const ImGuiWindowFlags sbFlags =
        ImGuiWindowFlags_NoDecoration |
        ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_NoDocking |
        ImGuiWindowFlags_NoScrollbar |
        ImGuiWindowFlags_NoScrollWithMouse |
        ImGuiWindowFlags_NoSavedSettings |
        ImGuiWindowFlags_NoNavFocus |
        ImGuiWindowFlags_NoBringToFrontOnFocus;

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(8.0f * m_dpiScale, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(6.0f * m_dpiScale, 0.0f));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, pal.statusBarBg);

    if (ImGui::Begin("##WorkbenchStatusBar", nullptr, sbFlags)) {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        if (dl) {
            dl->AddLine(barPos, ImVec2(barPos.x + barSize.x, barPos.y),
                        ImGui::GetColorU32(pal.border), 1.0f);
        }

        FactoryNodeEditor* activeEd = getActiveEditor();
        const float textY = std::max(0.0f, (barHeight - ImGui::GetTextLineHeight()) * 0.5f);
        const float btnH = std::max(18.0f, barHeight - 4.0f);
        const float btnY = std::max(0.0f, (barHeight - btnH) * 0.5f);
        const float padX = std::max(5.0f, 6.0f * m_dpiScale);

        auto drawVerticalDivider = [&]() {
            ImGui::SameLine();
            const ImVec2 p = ImGui::GetCursorScreenPos();
            ImGui::Dummy(ImVec2(5.0f * m_dpiScale, barHeight));
            if (dl) {
                const float x = std::floor(p.x + 2.5f * m_dpiScale) + 0.5f;
                dl->AddLine(ImVec2(x, barPos.y + 4.0f), ImVec2(x, barPos.y + barHeight - 4.0f),
                            ImGui::GetColorU32(pal.borderStrong), 1.0f);
            }
        };

        // Pre-compute Right Cluster width so Left Cluster breadcrumb can collapse cleanly without overlap (§7.3)
        const AppSettings& settings = SettingsManager::instance().getSettings();
        std::string rateUnitText;
        std::string precisionText;
        std::string zoomText;
        if (activeEd && activeEd->getGraph()) {
            rateUnitText = gamedata::rateUnitSuffix(activeEd->getGraph()->getRateUnit());
            precisionText = numfmt::displayPrecisionLabel(activeEd->getGraph()->getDisplayPrecision());
            zoomText = formatZoomPercentage(activeEd->getCurrentZoom());
        }
        const std::string densityText = std::string("Density: ") + nodeDensityShortLabel(settings.nodeDensity);
        const std::string linkStyleText = std::string("Links: ") + linkStyleShortLabel(settings.linkStyle);
        std::string snapText;
        if (settings.snapToGrid) {
            char snapBuf[32];
            std::snprintf(snapBuf, sizeof(snapBuf), "Snap: %.0fpx", grid_snap::clampGridSnapSize(settings.gridSnapSize));
            snapText = snapBuf;
        } else {
            snapText = "Snap: Off";
        }
        const std::string gridText = settings.showGrid ? "Grid: On" : "Grid: Off";

        auto measureBtn = [&](const std::string& label, bool useMathFont) -> float {
            ImFont* f = useMathFont ? FontRegistry::resolveMathFont() : ImGui::GetFont();
            const ImVec2 sz = f
                ? f->CalcTextSizeA(ImGui::GetFontSize(), FLT_MAX, 0.0f, label.c_str())
                : ImGui::CalcTextSize(label.c_str());
            return sz.x + padX * 2.0f;
        };

        const float sp = style.ItemSpacing.x;
        const float divW = 5.0f * m_dpiScale;

        // Pre-compute Notification Center bell & optional background activity indicator widths
        const NotificationSummary notifSummary = NotificationManager::instance().getSummary();
        const bool hasActivity = notifSummary.activeProgressCount > 0;
        const size_t overflowToastCount =
            (notifSummary.activeToastCount > NotificationManager::kMaxVisibleToasts)
                ? (notifSummary.activeToastCount - NotificationManager::kMaxVisibleToasts)
                : 0;

        const float spinnerIconSz = std::max(11.0f, std::round(12.0f * m_dpiScale));
        const float spinnerGap = std::round(5.0f * m_dpiScale);
        const float maxActivityBtnW = std::round(220.0f * m_dpiScale);
        std::string activityFullText;
        std::string activityDisplayText;
        float activityBtnW = 0.0f;
        if (hasActivity) {
            activityFullText = notifSummary.primaryProgressText.empty()
                ? "Working..."
                : notifSummary.primaryProgressText;
            if (notifSummary.primaryProgressFraction >= 0.0f) {
                char pctBuf[16];
                std::snprintf(pctBuf, sizeof(pctBuf), " %.0f%%",
                              std::round(notifSummary.primaryProgressFraction * 100.0f));
                activityFullText += pctBuf;
            }
            if (notifSummary.activeProgressCount > 1) {
                activityFullText += " (+" + std::to_string(notifSummary.activeProgressCount - 1) + ")";
            }
            const float overhead = padX * 2.0f + spinnerIconSz + spinnerGap;
            const float maxTextW = std::max(30.0f * m_dpiScale, maxActivityBtnW - overhead);
            activityDisplayText = activityFullText;
            if (ImGui::CalcTextSize(activityDisplayText.c_str()).x > maxTextW) {
                const float ellipsisTxtW = ImGui::CalcTextSize("...").x;
                while (activityDisplayText.size() > 1 &&
                       ImGui::CalcTextSize(activityDisplayText.c_str()).x + ellipsisTxtW > maxTextW) {
                    activityDisplayText.pop_back();
                }
                activityDisplayText += "...";
            }
            activityBtnW = std::min(maxActivityBtnW,
                                    overhead + ImGui::CalcTextSize(activityDisplayText.c_str()).x);
        }

        const float bellIconSz = std::max(13.0f, std::round(14.0f * m_dpiScale));
        std::string bellBadgeText;
        bool bellBadgeIsUnread = false;
        if (notifSummary.unreadCount > 0) {
            bellBadgeIsUnread = true;
            bellBadgeText = (notifSummary.unreadCount > 99) ? "99+" : std::to_string(notifSummary.unreadCount);
        } else if (overflowToastCount > 0) {
            bellBadgeText = "+" + std::to_string(overflowToastCount);
        }
        const float badgePadX = std::round(4.0f * m_dpiScale);
        const float badgeW = bellBadgeText.empty()
            ? 0.0f
            : (ImGui::CalcTextSize(bellBadgeText.c_str()).x + badgePadX * 2.0f);
        const float badgeGap = bellBadgeText.empty() ? 0.0f : std::round(4.0f * m_dpiScale);
        const float bellBtnW = padX * 2.0f + bellIconSz + badgeGap + badgeW;

        const float notifClusterW = divW + sp + (hasActivity ? (activityBtnW + sp) : 0.0f) + bellBtnW;

        float rightTotalW = measureBtn(densityText, false) + sp +
                            measureBtn(linkStyleText, false) + sp +
                            measureBtn(snapText, false) + sp +
                            measureBtn(gridText, false) + sp +
                            notifClusterW;
        if (activeEd && activeEd->getGraph()) {
            rightTotalW += measureBtn(rateUnitText, true) + sp +
                           measureBtn(precisionText, true) + sp +
                           divW + sp +
                           sp + measureBtn(zoomText, true);
        }
        const float rightStartX = barSize.x - rightTotalW - 8.0f * m_dpiScale;

        // --- Left Cluster: Active Pack · Subgraph Breadcrumb · Solver Status & Time / Problems · Selection Count ---
        if (activeEd && activeEd->getGraph()) {
            FactoryGraph& activeGraph = *activeEd->getGraph();
            const auto& gd = activeGraph.getGameData();
            std::string packLabel = gd.game.name.empty() ? gd.game.id : gd.game.name;
            if (!gd.game.data_version.empty()) {
                packLabel += " " + gd.game.data_version;
            }
            if (packLabel.empty()) {
                packLabel = "Untitled Pack";
            }
            const ImVec2 packTxtSz = ImGui::CalcTextSize(packLabel.c_str());
            const float packBtnW = packTxtSz.x + padX * 2.0f;
            ImGui::SetCursorPosY(btnY);
            const ImVec2 packBtnPos = ImGui::GetCursorScreenPos();
            if (ImGui::InvisibleButton("##sb_pack_btn", ImVec2(packBtnW, btnH))) {
                openMigratePackModal();
            }
            const bool packHov = ImGui::IsItemHovered();
            if (dl && packHov) {
                dl->AddRectFilled(packBtnPos, ImVec2(packBtnPos.x + packBtnW, packBtnPos.y + btnH),
                                  ImGui::GetColorU32(pal.buttonHover), style.FrameRounding);
            }
            if (dl) {
                dl->AddText(ImVec2(packBtnPos.x + padX, packBtnPos.y + (btnH - packTxtSz.y) * 0.5f),
                            ImGui::GetColorU32(pal.textPrimary),
                            packLabel.c_str());
            }
            if (packHov) {
                ImGui::SetTooltip("Active pack: %s\nID: %s\nClick to switch or migrate game data pack",
                                  packLabel.c_str(),
                                  gd.game.id.empty() ? "(none)" : gd.game.id.c_str());
            }

            drawVerticalDivider();

            // Pre-compute Solver Status / Problems button width to budget breadcrumb width cleanly
            const ProblemCounts counts = activeEd->getProblemCounts();
            const DebugInfo& dbg = activeEd->getDebugInfo();
            const bool solverOk = (dbg.lastSolverResult == FactorySolver::SolverResultStatus::SUCCESS);
            char statusText[96];
            if (!solverOk) {
                std::snprintf(statusText, sizeof(statusText), "%s", dbg.lastSolverStatus.c_str());
            } else if (counts.total() > 0) {
                std::snprintf(statusText, sizeof(statusText), "%zu %s  %.1f ms",
                              counts.total(),
                              counts.total() == 1 ? "problem" : "problems",
                              dbg.lastTotalSolveDurationMs);
            } else {
                std::snprintf(statusText, sizeof(statusText), "%.1f ms", dbg.lastTotalSolveDurationMs);
            }

            const float glyphSz = std::max(11.0f, ImGui::GetFontSize() * 0.80f);
            ImFont* mathFont = FontRegistry::resolveMathFont();
            const float fontSize = ImGui::GetFontSize();
            const ImVec2 txtSz = mathFont
                ? mathFont->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, statusText)
                : ImGui::CalcTextSize(statusText);
            const float statusBtnW = padX * 2.0f + glyphSz + 5.0f + txtSz.x;

            // --- Subgraph Breadcrumb Path + Optional [MUTED] Pill (Subgraphs spec §7.3, S13) ---
            const uint64_t activeSgId = activeEd->getActiveSubgraphId();
            const std::vector<uint64_t> pathIds = activeGraph.getSubgraphPath(activeSgId);
            struct BreadcrumbSeg {
                uint64_t id = kRootSubgraphId;
                std::string label;
                float width = 0.0f;
            };
            const float segPadX = std::max(4.0f, 5.0f * m_dpiScale);
            const float chevSlotW = std::max(10.0f, 12.0f * m_dpiScale);
            const float chevSz = std::max(6.5f, 7.5f * m_dpiScale);
            std::vector<BreadcrumbSeg> segs;
            segs.reserve(pathIds.size());
            std::vector<float> segWidths;
            segWidths.reserve(pathIds.size());
            for (uint64_t id : pathIds) {
                BreadcrumbSeg seg;
                seg.id = id;
                if (id == kRootSubgraphId) {
                    seg.label = "Root";
                } else if (const Subgraph* sg = activeGraph.getSubgraph(id)) {
                    seg.label = sg->name.empty() ? ("Subgraph " + std::to_string(id)) : sg->name;
                } else {
                    seg.label = "Subgraph " + std::to_string(id);
                }
                seg.width = ImGui::CalcTextSize(seg.label.c_str()).x + segPadX * 2.0f;
                segWidths.push_back(seg.width);
                segs.push_back(std::move(seg));
            }

            const bool showMutedPill =
                (activeSgId != kRootSubgraphId) && activeGraph.isSubgraphEffectivelyMuted(activeSgId);
            const char* mutedLabel = "MUTED";
            const float mutedPillPadX = std::max(4.0f, 5.0f * m_dpiScale);
            const float mutedPillW = showMutedPill
                ? (ImGui::CalcTextSize(mutedLabel).x + mutedPillPadX * 2.0f + 4.0f * m_dpiScale)
                : 0.0f;
            const float ellipsisW = ImGui::CalcTextSize("...").x + segPadX * 2.0f;

            const float bcStartX = std::max(0.0f, ImGui::GetItemRectMax().x - barPos.x);
            const float reserveAfterBc = divW + sp * 3.0f + statusBtnW + mutedPillW + 16.0f * m_dpiScale;
            const float maxBcWidth = std::max(80.0f * m_dpiScale, rightStartX - bcStartX - reserveAfterBc);
            const BreadcrumbLayout bcLayout = computeBreadcrumbLayout(segWidths, chevSlotW, ellipsisW, maxBcWidth);

            const std::string fullPathText = (activeSgId == kRootSubgraphId)
                ? "Root"
                : ("Root / " + activeGraph.formatSubgraphPath(activeSgId, " / "));

            ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0.0f, 0.0f));
            bool needChevron = false;

            auto drawBreadcrumbChevron = [&]() {
                ImGui::SameLine();
                ImGui::SetCursorPosY(btnY);
                const ImVec2 p = ImGui::GetCursorScreenPos();
                ImGui::Dummy(ImVec2(chevSlotW, btnH));
                if (dl) {
                    ui_icons::drawChevron(dl,
                                          ImVec2(p.x + chevSlotW * 0.5f, p.y + btnH * 0.5f),
                                          chevSz,
                                          ImGui::GetColorU32(pal.textMuted),
                                          ui_icons::ChevronDir::Right,
                                          1.3f);
                }
            };

            auto drawBreadcrumbSegment = [&](size_t segIdx) {
                if (needChevron) {
                    drawBreadcrumbChevron();
                }
                needChevron = true;

                const BreadcrumbSeg& seg = segs[segIdx];
                const bool isCurrent = (segIdx + 1 == segs.size());
                const bool isImmediateParent = (!isCurrent && segIdx + 2 == segs.size());

                ImGui::SameLine();
                ImGui::SetCursorPosY(btnY);
                const ImVec2 segPos = ImGui::GetCursorScreenPos();
                char btnId[48];
                std::snprintf(btnId, sizeof(btnId), "##sb_bc_%" PRIu64, seg.id);
                if (ImGui::InvisibleButton(btnId, ImVec2(seg.width, btnH)) && !isCurrent) {
                    activeEd->enterSubgraph(seg.id, /*recordHistory=*/true);
                }
                const bool hovered = ImGui::IsItemHovered();
                if (dl && hovered && !isCurrent) {
                    dl->AddRectFilled(segPos, ImVec2(segPos.x + seg.width, segPos.y + btnH),
                                      ImGui::GetColorU32(pal.buttonHover), style.FrameRounding);
                }
                if (dl) {
                    const ImVec2 labelSz = ImGui::CalcTextSize(seg.label.c_str());
                    const ImVec4 textCol = (isCurrent || hovered) ? pal.textPrimary : pal.textMuted;
                    dl->AddText(ImVec2(segPos.x + segPadX, segPos.y + (btnH - labelSz.y) * 0.5f),
                                ImGui::GetColorU32(textCol),
                                seg.label.c_str());
                }
                if (hovered) {
                    if (isCurrent) {
                        ImGui::SetTooltip("Active graph scope: %s", fullPathText.c_str());
                    } else if (isImmediateParent) {
                        ImGui::SetTooltip("Step out to %s (Q / Backspace / Alt+Up)", seg.label.c_str());
                    } else {
                        ImGui::SetTooltip("Jump to %s", seg.label.c_str());
                    }
                }
            };

            for (size_t idx : bcLayout.leading_indices) {
                drawBreadcrumbSegment(idx);
            }
            if (bcLayout.is_collapsed()) {
                if (needChevron) {
                    drawBreadcrumbChevron();
                }
                needChevron = true;
                ImGui::SameLine();
                ImGui::SetCursorPosY(btnY);
                const ImVec2 ellPos = ImGui::GetCursorScreenPos();
                if (ImGui::InvisibleButton("##sb_bc_ellipsis", ImVec2(ellipsisW, btnH))) {
                    ImGui::OpenPopup("##sb_breadcrumb_overflow");
                }
                const bool ellHov = ImGui::IsItemHovered();
                if (dl && ellHov) {
                    dl->AddRectFilled(ellPos, ImVec2(ellPos.x + ellipsisW, ellPos.y + btnH),
                                      ImGui::GetColorU32(pal.buttonHover), style.FrameRounding);
                }
                if (dl) {
                    const ImVec2 ellSz = ImGui::CalcTextSize("...");
                    dl->AddText(ImVec2(ellPos.x + segPadX, ellPos.y + (btnH - ellSz.y) * 0.5f),
                                ImGui::GetColorU32(ellHov ? pal.textPrimary : pal.textMuted),
                                "...");
                }
                if (ellHov) {
                    ImGui::SetTooltip("Show %zu collapsed ancestor %s",
                                      bcLayout.collapsed_indices.size(),
                                      bcLayout.collapsed_indices.size() == 1 ? "subgraph" : "subgraphs");
                }
                if (ImGui::BeginPopup("##sb_breadcrumb_overflow")) {
                    for (size_t cIdx : bcLayout.collapsed_indices) {
                        const BreadcrumbSeg& seg = segs[cIdx];
                        ImGui::PushID(static_cast<int>(seg.id));
                        if (ImGui::MenuItem(seg.label.c_str())) {
                            activeEd->enterSubgraph(seg.id, /*recordHistory=*/true);
                        }
                        ImGui::PopID();
                    }
                    ImGui::EndPopup();
                }
                for (size_t idx : bcLayout.trailing_indices) {
                    drawBreadcrumbSegment(idx);
                }
            }
            ImGui::PopStyleVar(); // ItemSpacing

            if (showMutedPill) {
                ImGui::SameLine(0.0f, 4.0f * m_dpiScale);
                const float pillH = std::max(14.0f, btnH - 2.0f);
                const float pillY = std::max(0.0f, (barHeight - pillH) * 0.5f);
                const ImVec2 mutedTxtSz = ImGui::CalcTextSize(mutedLabel);
                const float pillW = mutedTxtSz.x + mutedPillPadX * 2.0f;
                ImGui::SetCursorPosY(pillY);
                const ImVec2 pillPos = ImGui::GetCursorScreenPos();
                ImGui::InvisibleButton("##sb_bc_muted_pill", ImVec2(pillW, pillH));
                if (dl) {
                    const ImVec4 pillBg(pal.statusMuted.x, pal.statusMuted.y, pal.statusMuted.z, 0.22f);
                    dl->AddRectFilled(pillPos, ImVec2(pillPos.x + pillW, pillPos.y + pillH),
                                      ImGui::GetColorU32(pillBg), 3.0f);
                    dl->AddRect(pillPos, ImVec2(pillPos.x + pillW, pillPos.y + pillH),
                                ImGui::GetColorU32(pal.statusMuted), 3.0f, 0, 1.0f);
                    dl->AddText(ImVec2(pillPos.x + mutedPillPadX, pillPos.y + (pillH - mutedTxtSz.y) * 0.5f),
                                ImGui::GetColorU32(pal.textPrimary),
                                mutedLabel);
                }
                if (ImGui::IsItemHovered()) {
                    const auto mutingAnc = activeGraph.getEffectiveMutingAncestor(activeSgId);
                    const Subgraph* ancSg = mutingAnc ? activeGraph.getSubgraph(*mutingAnc) : nullptr;
                    const std::string ancName = (ancSg && !ancSg->name.empty()) ? ancSg->name : "Subgraph";
                    ImGui::SetTooltip("Muted by '%s' (press M on card to unmute)", ancName.c_str());
                }
            }

            drawVerticalDivider();

            // Clickable Solver Status + Time + Problems indicator (vector glyph, zero Unicode dingbats)
            ImGui::SameLine();
            ImGui::SetCursorPosY(btnY);
            const ImVec2 sbBtnPos = ImGui::GetCursorScreenPos();
            if (ImGui::InvisibleButton("##sb_problems_btn", ImVec2(statusBtnW, btnH))) {
                m_showProblems = !m_showProblems;
                m_focusProblemsPanelNextFrame = m_showProblems;
            }
            const bool sbHov = ImGui::IsItemHovered();
            if (dl && (sbHov || m_showProblems)) {
                const ImVec4 bgCol = m_showProblems
                    ? (sbHov ? pal.frameBgActive : pal.frameBgHover)
                    : pal.buttonHover;
                dl->AddRectFilled(sbBtnPos, ImVec2(sbBtnPos.x + statusBtnW, sbBtnPos.y + btnH),
                                  ImGui::GetColorU32(bgCol),
                                  style.FrameRounding);
            }
            ImVec4 statusCol = pal.statusOk;
            if (!solverOk || counts.errors > 0) statusCol = pal.statusError;
            else if (counts.bottlenecks > 0) statusCol = pal.statusBottleneck;
            else if (counts.warnings > 0) statusCol = pal.statusWarning;

            const ImVec2 glyphCenter(sbBtnPos.x + padX + glyphSz * 0.5f, sbBtnPos.y + btnH * 0.5f);
            if (!solverOk || counts.errors > 0) {
                ui_icons::drawErrorCircle(dl, glyphCenter, glyphSz, ImGui::GetColorU32(statusCol));
            } else if (counts.total() > 0) {
                ui_icons::drawWarningTriangle(dl, glyphCenter, glyphSz, ImGui::GetColorU32(statusCol));
            } else {
                ui_icons::drawCheckmark(dl, glyphCenter, glyphSz, ImGui::GetColorU32(statusCol));
            }
            if (dl) {
                dl->AddText(mathFont, fontSize,
                            ImVec2(sbBtnPos.x + padX + glyphSz + 5.0f, sbBtnPos.y + (btnH - txtSz.y) * 0.5f),
                            ImGui::GetColorU32(counts.total() > 0 || !solverOk ? statusCol : pal.textPrimary),
                            statusText);
            }
            if (sbHov) {
                ImGui::SetTooltip("Solver: %s (%.2f ms)\nErrors: %zu | Warnings: %zu | Bottlenecks: %zu\nClick to toggle Problems panel",
                                  dbg.lastSolverStatus.c_str(), dbg.lastTotalSolveDurationMs,
                                  counts.errors, counts.warnings, counts.bottlenecks);
            }

            const size_t selCount = activeEd->getSelectedNodeIds().size() +
                                    activeEd->getSelectedSubgraphIds().size() +
                                    activeEd->getSelectedPortalIds().size() +
                                    activeEd->getSelectedLinkIds().size();
            if (selCount > 0) {
                drawVerticalDivider();
                ImGui::SameLine();
                ImGui::SetCursorPosY(textY);
                ScopedFont mf(FontRegistry::resolveMathFont());
                ImGui::TextDisabled("%zu selected", selCount);
            }
        } else if (!m_pendingLoads.empty()) {
            ImGui::SetCursorPosY(textY);
            if (m_pendingLoads.size() == 1) {
                ImGui::TextDisabled("Loading project...");
            } else {
                ImGui::TextDisabled("Loading %zu projects...", m_pendingLoads.size());
            }
        } else {
            ImGui::SetCursorPosY(textY);
            ImGui::TextDisabled("No project open");
        }

        // --- Right Cluster: [Project Display: Rate Unit | Precision] | [App View: Density | Links | Snap | Grid | Zoom %] | [Activity | Bell] ---
        const bool showFullRightCluster = (rightStartX > ImGui::GetCursorPosX() + 8.0f);
        if (showFullRightCluster) {
            ImGui::SameLine();
            ImGui::SetCursorPos(ImVec2(rightStartX, btnY));

            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(padX, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, pal.buttonHover);
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, pal.buttonActive);

            // 1. Project Display controls (Rate Unit, Precision)
            if (activeEd && activeEd->getGraph()) {
                FactoryGraph& graph = *activeEd->getGraph();
                {
                    ScopedFont mf(FontRegistry::resolveMathFont());
                    if (ImGui::Button((rateUnitText + "##sb_rate_unit").c_str(),
                                      ImVec2(measureBtn(rateUnitText, true), btnH))) {
                        ImGui::OpenPopup("##sb_rate_unit_popup");
                    }
                }
                if (ImGui::IsItemHovered()) {
                    ImGui::SetTooltip("Project Rate Unit (saved in .fpp, undoable)");
                }
                if (ImGui::BeginPopup("##sb_rate_unit_popup")) {
                    const gamedata::RateUnit curUnit = graph.getRateUnit();
                    const auto& gd = graph.getGameData();
                    const gamedata::RateUnit candidates[] = {
                        gamedata::RateUnit::PerTick,
                        gamedata::RateUnit::PerSecond,
                        gamedata::RateUnit::PerMinute,
                        gamedata::RateUnit::PerHour
                    };
                    for (gamedata::RateUnit u : candidates) {
                        if (u == gamedata::RateUnit::PerTick &&
                            (!gd.units.has_ticks_per_second || gd.units.ticks_per_second <= 0.0)) {
                            continue;
                        }
                        const bool sel = (u == curUnit);
                        const std::string lbl = gamedata::rateUnitSuffix(u);
                        ScopedFont mf(FontRegistry::resolveMathFont());
                        if (ImGui::Selectable(lbl.c_str(), sel) && !sel) {
                            activeEd->executeCommand(std::make_unique<SetRateUnitCommand>(curUnit, u));
                        }
                    }
                    ImGui::EndPopup();
                }

                ImGui::SameLine();
                ImGui::SetCursorPosY(btnY);
                {
                    ScopedFont mf(FontRegistry::resolveMathFont());
                    if (ImGui::Button((precisionText + "##sb_precision").c_str(),
                                      ImVec2(measureBtn(precisionText, true), btnH))) {
                        ImGui::OpenPopup("##sb_precision_popup");
                    }
                }
                if (ImGui::IsItemHovered()) {
                    ImGui::SetTooltip("Project Display Precision (saved in .fpp, undoable)");
                }
                if (ImGui::BeginPopup("##sb_precision_popup")) {
                    const numfmt::DisplayPrecision curPrec = graph.getDisplayPrecision();
                    const numfmt::DisplayPrecision precisions[] = {
                        numfmt::DisplayPrecision::Auto,
                        numfmt::DisplayPrecision::Fixed0,
                        numfmt::DisplayPrecision::Fixed1,
                        numfmt::DisplayPrecision::Fixed2,
                        numfmt::DisplayPrecision::Fixed3,
                        numfmt::DisplayPrecision::Fixed4
                    };
                    for (numfmt::DisplayPrecision p : precisions) {
                        const bool sel = (p == curPrec);
                        ScopedFont mf(FontRegistry::resolveMathFont());
                        if (ImGui::Selectable(numfmt::displayPrecisionLabel(p), sel) && !sel) {
                            activeEd->executeCommand(std::make_unique<SetDisplayPrecisionCommand>(curPrec, p));
                        }
                    }
                    ImGui::EndPopup();
                }

                // Vertical divider separating Project Display settings from App/Canvas View settings
                drawVerticalDivider();
                ImGui::SameLine();
                ImGui::SetCursorPosY(btnY);
            }

            // 2. App & Canvas View controls (Density, Link Style, Grid, Zoom %)
            if (ImGui::Button((densityText + "##sb_density").c_str(),
                              ImVec2(measureBtn(densityText, false), btnH))) {
                ImGui::OpenPopup("##sb_density_popup");
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Node Card Density (Minimal / Default / Detailed)");
            }
            if (ImGui::BeginPopup("##sb_density_popup")) {
                const NodeDensity options[] = { NodeDensity::Minimal, NodeDensity::Default, NodeDensity::Detailed };
                for (NodeDensity d : options) {
                    const bool sel = (settings.nodeDensity == d);
                    if (ImGui::Selectable(nodeDensityDisplayLabel(d), sel) && !sel) {
                        AppSettings updated = settings;
                        updated.nodeDensity = d;
                        SettingsManager::instance().setSettings(updated);
                        SettingsManager::instance().save();
                    }
                }
                ImGui::EndPopup();
            }

            ImGui::SameLine();
            ImGui::SetCursorPosY(btnY);
            if (ImGui::Button((linkStyleText + "##sb_link_style").c_str(),
                              ImVec2(measureBtn(linkStyleText, false), btnH))) {
                ImGui::OpenPopup("##sb_link_style_popup");
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Wire Link Style (Bezier / Straight / Right-Angle)");
            }
            if (ImGui::BeginPopup("##sb_link_style_popup")) {
                const LinkStyle styles[] = { LinkStyle::Bezier, LinkStyle::Straight, LinkStyle::RightAngle };
                for (LinkStyle s : styles) {
                    const bool sel = (settings.linkStyle == s);
                    if (ImGui::Selectable(linkStyleDisplayLabel(s), sel) && !sel) {
                        AppSettings updated = settings;
                        updated.linkStyle = s;
                        SettingsManager::instance().setSettings(updated);
                        SettingsManager::instance().save();
                    }
                }
                ImGui::EndPopup();
            }

            ImGui::SameLine();
            ImGui::SetCursorPosY(btnY);
            if (ImGui::Button((snapText + "##sb_snap").c_str(),
                              ImVec2(measureBtn(snapText, false), btnH))) {
                AppSettings updated = settings;
                updated.snapToGrid = !updated.snapToGrid;
                SettingsManager::instance().setSettings(updated);
                SettingsManager::instance().save();
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Toggle Grid Snapping (%.0f px)\nAlt modifier: %s (configurable in Settings -> Editor)",
                                  grid_snap::clampGridSnapSize(settings.gridSnapSize),
                                  snapModifierModeDisplayLabel(settings.snapModifierMode));
            }

            ImGui::SameLine();
            ImGui::SetCursorPosY(btnY);
            if (ImGui::Button((gridText + "##sb_grid").c_str(),
                              ImVec2(measureBtn(gridText, false), btnH))) {
                AppSettings updated = settings;
                updated.showGrid = !updated.showGrid;
                SettingsManager::instance().setSettings(updated);
                SettingsManager::instance().save();
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Toggle Canvas Background Grid");
            }

            if (activeEd && activeEd->getGraph()) {
                ImGui::SameLine();
                ImGui::SetCursorPosY(btnY);
                {
                    ScopedFont mf(FontRegistry::resolveMathFont());
                    if (ImGui::Button((zoomText + "##sb_zoom").c_str(),
                                      ImVec2(measureBtn(zoomText, true), btnH))) {
                        resetZoomActiveEditor();
                    }
                }
                if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) {
                    fitViewActiveEditor();
                }
                if (ImGui::IsItemHovered()) {
                    ImGui::SetTooltip("Left-click: Reset Zoom to 100%% (Ctrl+0)\nRight-click: Fit View (F)");
                }
            }

            ImGui::PopStyleColor(3);
            ImGui::PopStyleVar();

            drawVerticalDivider();
        }

        const float leftRightEdge = std::max(0.0f, ImGui::GetItemRectMax().x - barPos.x);
        const float compactNotifW = bellBtnW + (hasActivity ? (activityBtnW + sp) : 0.0f);
        const float compactStartX = std::max(leftRightEdge + 4.0f,
                                             barSize.x - compactNotifW - 8.0f * m_dpiScale);

        // 3. Background Activity Spinner + Notification Center Bell (right-most status bar controls)
        bool hasToggleBounds = false;
        if (hasActivity) {
            ImGui::SameLine();
            if (!showFullRightCluster) {
                ImGui::SetCursorPosX(compactStartX);
            }
            ImGui::SetCursorPosY(btnY);
            const ImVec2 actPos = ImGui::GetCursorScreenPos();
            m_notifToggleRectMinX = actPos.x;
            m_notifToggleRectMinY = actPos.y;
            m_notifToggleRectMaxX = actPos.x + activityBtnW;
            m_notifToggleRectMaxY = actPos.y + btnH;
            hasToggleBounds = true;
            if (ImGui::InvisibleButton("##sb_activity_btn", ImVec2(activityBtnW, btnH))) {
                m_showNotificationCenter = !m_showNotificationCenter;
                m_notificationCenterOpenedThisFrame = m_showNotificationCenter;
            }
            const bool actHov = ImGui::IsItemHovered();
            if (dl && (actHov || m_showNotificationCenter)) {
                const ImVec4 bgCol = m_showNotificationCenter
                    ? (actHov ? pal.frameBgActive : pal.frameBgHover)
                    : pal.buttonHover;
                dl->AddRectFilled(actPos, ImVec2(actPos.x + activityBtnW, actPos.y + btnH),
                                  ImGui::GetColorU32(bgCol),
                                  style.FrameRounding);
            }
            if (dl) {
                const float angle = static_cast<float>(std::fmod(ImGui::GetTime() * 4.5, 6.283185307179586));
                const ImVec2 spinCenter(actPos.x + padX + spinnerIconSz * 0.5f, actPos.y + btnH * 0.5f);
                ui_icons::drawSpinner(dl, spinCenter, spinnerIconSz * 0.42f,
                                      ImGui::GetColorU32(pal.accent), angle,
                                      std::max(1.4f, 1.5f * m_dpiScale));
                const ImVec2 txtSz = ImGui::CalcTextSize(activityDisplayText.c_str());
                dl->AddText(ImVec2(actPos.x + padX + spinnerIconSz + spinnerGap,
                                   actPos.y + (btnH - txtSz.y) * 0.5f),
                            ImGui::GetColorU32(pal.textPrimary),
                            activityDisplayText.c_str());
            }
            if (actHov) {
                ImGui::SetTooltip("%zu active background %s\n%s\nClick to open Notification Center",
                                  notifSummary.activeProgressCount,
                                  notifSummary.activeProgressCount == 1 ? "task" : "tasks",
                                  activityFullText.c_str());
            }
        }

        ImGui::SameLine();
        if (!showFullRightCluster && !hasActivity) {
            ImGui::SetCursorPosX(compactStartX);
        }
        ImGui::SetCursorPosY(btnY);
        const ImVec2 bellPos = ImGui::GetCursorScreenPos();
        if (hasToggleBounds) {
            m_notifToggleRectMinX = std::min(m_notifToggleRectMinX, bellPos.x);
            m_notifToggleRectMinY = std::min(m_notifToggleRectMinY, bellPos.y);
            m_notifToggleRectMaxX = std::max(m_notifToggleRectMaxX, bellPos.x + bellBtnW);
            m_notifToggleRectMaxY = std::max(m_notifToggleRectMaxY, bellPos.y + btnH);
        } else {
            m_notifToggleRectMinX = bellPos.x;
            m_notifToggleRectMinY = bellPos.y;
            m_notifToggleRectMaxX = bellPos.x + bellBtnW;
            m_notifToggleRectMaxY = bellPos.y + btnH;
        }
        if (ImGui::InvisibleButton("##sb_notif_bell_btn", ImVec2(bellBtnW, btnH))) {
            m_showNotificationCenter = !m_showNotificationCenter;
            m_notificationCenterOpenedThisFrame = m_showNotificationCenter;
        }
        const bool bellHov = ImGui::IsItemHovered();
        if (dl && (bellHov || m_showNotificationCenter)) {
            const ImVec4 bgCol = m_showNotificationCenter
                ? (bellHov ? pal.frameBgActive : pal.frameBgHover)
                : pal.buttonHover;
            dl->AddRectFilled(bellPos, ImVec2(bellPos.x + bellBtnW, bellPos.y + btnH),
                              ImGui::GetColorU32(bgCol),
                              style.FrameRounding);
        }
        if (dl) {
            ImVec4 bellCol = (m_showNotificationCenter || bellHov || notifSummary.unreadCount > 0)
                ? pal.textPrimary
                : pal.textMuted;
            if (notifSummary.hasUnreadError) {
                bellCol = pal.statusError;
            } else if (notifSummary.hasUnreadWarning) {
                bellCol = pal.statusWarning;
            }
            const ImVec2 bellCenter(bellPos.x + padX + bellIconSz * 0.5f, bellPos.y + btnH * 0.5f);
            ui_icons::drawBell(dl, bellCenter, bellIconSz, ImGui::GetColorU32(bellCol),
                               /*filled=*/m_showNotificationCenter || notifSummary.unreadCount > 0,
                               std::max(1.25f, 1.35f * m_dpiScale));

            if (!bellBadgeText.empty()) {
                const float bx = bellPos.x + padX + bellIconSz + badgeGap;
                const ImVec2 badgeTxtSz = ImGui::CalcTextSize(bellBadgeText.c_str());
                if (bellBadgeIsUnread) {
                    const float pillH = std::max(13.0f * m_dpiScale, badgeTxtSz.y + 1.0f);
                    const float pillY = bellPos.y + (btnH - pillH) * 0.5f;
                    ImVec4 pillBg = pal.accent;
                    if (notifSummary.hasUnreadError) pillBg = pal.statusError;
                    else if (notifSummary.hasUnreadWarning) pillBg = pal.statusWarning;
                    const ImVec4 pillFg = ui_icons::contrastingTextColor(pillBg);
                    dl->AddRectFilled(ImVec2(bx, pillY), ImVec2(bx + badgeW, pillY + pillH),
                                      ImGui::GetColorU32(pillBg), pillH * 0.5f);
                    dl->AddText(ImVec2(bx + badgePadX, pillY + (pillH - badgeTxtSz.y) * 0.5f),
                                ImGui::GetColorU32(pillFg),
                                bellBadgeText.c_str());
                } else {
                    dl->AddText(ImVec2(bx + badgePadX, bellPos.y + (btnH - badgeTxtSz.y) * 0.5f),
                                ImGui::GetColorU32(pal.textMuted),
                                bellBadgeText.c_str());
                }
            }
        }
        if (bellHov) {
            if (overflowToastCount > 0) {
                ImGui::SetTooltip("Notifications (%zu unread, +%zu more active %s)\nClick to toggle Notification Center",
                                  notifSummary.unreadCount,
                                  overflowToastCount,
                                  overflowToastCount == 1 ? "toast" : "toasts");
            } else if (notifSummary.unreadCount > 0) {
                ImGui::SetTooltip("Notifications (%zu unread)\nClick to toggle Notification Center",
                                  notifSummary.unreadCount);
            } else if (notifSummary.historyCount > 0) {
                ImGui::SetTooltip("Notifications (%zu in history)\nClick to toggle Notification Center",
                                  notifSummary.historyCount);
            } else {
                ImGui::SetTooltip("No notifications\nClick to toggle Notification Center");
            }
        }
    }
    ImGui::End();

    ImGui::PopStyleColor();
    ImGui::PopStyleVar(4);

    return barHeight;
}

void Application::drawShortcutsModal() {
    if (m_showShortcutsModal) {
        ImGui::OpenPopup("Keyboard Shortcuts###shortcuts_modal");
    }

    ImVec2 center = ImGui::GetMainViewport()->GetCenter();
    ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(580.0f * m_dpiScale, 520.0f * m_dpiScale), ImGuiCond_FirstUseEver);

    bool open = m_showShortcutsModal;
    if (ImGui::BeginPopupModal("Keyboard Shortcuts###shortcuts_modal", &open)) {
        const theme::ThemePalette& pal = theme::getActiveThemePalette();
        auto drawCategory = [&](const char* title,
                                const std::vector<std::pair<const char*, const char*>>& rows) {
            ImGui::Spacing();
            ImGui::TextColored(pal.accent, "%s", title);
            ImGui::Separator();
            if (ImGui::BeginTable(title, 2, ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_RowBg)) {
                ImGui::TableSetupColumn("Shortcut", ImGuiTableColumnFlags_WidthFixed, 175.0f * m_dpiScale);
                ImGui::TableSetupColumn("Action", ImGuiTableColumnFlags_WidthStretch);
                for (const auto& [key, desc] : rows) {
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    {
                        ScopedFont mf(FontRegistry::resolveMathFont());
                        ImGui::TextUnformatted(key);
                    }
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(desc);
                }
                ImGui::EndTable();
            }
        };

        ImGui::BeginChild("##shortcuts_scroll", ImVec2(0.0f, -ImGui::GetFrameHeightWithSpacing() - 6.0f), false);
        drawCategory("File & Tabs", {
            {"Ctrl+N", "New Project"},
            {"Ctrl+O", "Open Project"},
            {"Ctrl+S", "Save Active Project (works from panels)"},
            {"Ctrl+Shift+S", "Save Project As..."},
            {"Ctrl+W", "Close Active Project Tab"},
            {"Ctrl+Shift+T", "Reopen Last Closed Project"},
            {"Ctrl+Q", "Quit Application"}
        });
        drawCategory("Edit & Selection", {
            {"Ctrl+Z", "Undo (works from canvas and panels)"},
            {"Ctrl+Y / Ctrl+Shift+Z", "Redo (works from canvas and panels)"},
            {"Ctrl+X / Ctrl+C / Ctrl+V", "Cut / Copy / Paste (canvas focused)"},
            {"Ctrl+Shift+V", "Paste Special (preserve external wires)"},
            {"Ctrl+D", "Duplicate Selection (+offset)"},
            {"Ctrl+A", "Select All Nodes"},
            {"Delete", "Delete Selected Nodes, Subgraphs, Portals, Links, or Waypoint"},
            {"M", "Mute / Unmute Selected Node(s) or Subgraph(s)"},
            {"Ctrl+L", "Auto-Arrange Selection (2+ items)"},
            {"Ctrl+Shift+L", "Auto-Arrange Whole Canvas"},
            {"F2", "Rename Selected Subgraph"}
        });
        drawCategory("Subgraphs & Scope Navigation", {
            {"Ctrl+G", "Group Selection into Subgraph"},
            {"Ctrl+Shift+G", "Ungroup Selected Subgraph(s)"},
            {"E / Enter / Double-Click", "Step Into Subgraph Card or Jump to Portal Peer"},
            {"Q / Backspace / Alt+Up", "Step Out to Parent Subgraph"},
            {"Mouse4 / Alt+Left", "Navigate Back in Subgraph History"},
            {"Mouse5 / Alt+Right", "Navigate Forward in Subgraph History"}
        });
        drawCategory("Navigation & View", {
            {"Ctrl+F", "Find Node in Graph Explorer"},
            {"F", "Fit All Nodes in View"},
            {"Shift+F", "Fit Selected Nodes in View"},
            {"Ctrl+0", "Reset Canvas Zoom to 100%"},
            {"Z", "Show Flow Animation"},
            {"Ctrl+/", "Toggle Keyboard Shortcuts Reference"},
            {"F3", "Toggle Debug Window"}
        });
        drawCategory("Canvas & Mouse Interactions", {
            {"Right-Click Canvas", "Open Recipe Picker"},
            {"Drag Pin -> Canvas", "Open Filtered Recipe Picker"},
            {"Shift + Drag Pin -> Canvas", "Create Connected Resource Import / Export"},
            {"Alt (Tap / Hold)", "Toggle Grid Snapping (or Hold to Invert in Settings)"},
            {"Alt + Click Link", "Delete Link Immediately"},
            {"Alt + Drag Canvas", "Link Selection Marquee"},
            {"Double-Click Link", "Insert Waypoint on Link"},
            {"Double-Click Label / Waypoint", "Delete Waypoint"},
            {"Drag Link Label / Waypoint", "Route Wire / Move Waypoint"},
            {"Double-Click Pin", "Quick Pin Constraint Popover"},
            {"Right-Click Machine Count", "Open Machine Constraint Popover (or Double-Click)"},
            {"Enter (Math Input)", "Evaluate Formula (e.g. 144*16) and Commit"}
        });
        drawCategory("Recipe Picker", {
            {"Up / Down / PgUp / PgDn", "Navigate Recipe Rows"},
            {"Tab / Shift+Tab", "Cycle Machine / Category Tabs"},
            {"Enter", "Place Highlighted Recipe"},
            {"Esc", "Close Recipe Picker"}
        });
        ImGui::EndChild();

        ImGui::Separator();
        if (ImGui::Button("Close", ImVec2(100.0f * m_dpiScale, 0.0f)) ||
            ImGui::IsKeyPressed(ImGuiKey_Escape)) {
            open = false;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
    m_showShortcutsModal = open;
}

void Application::applyThemeToEditor(FactoryNodeEditor* editor) {
    if (!editor) return;
    const AppSettings& settings = SettingsManager::instance().getSettings();
    const theme::ThemePalette& palette = theme::getThemePalette(settings.themeName);
    ed::EditorContext* prevCtx = ed::GetCurrentEditor();
    ed::SetCurrentEditor(editor->getContext());
    theme::applyNodeEditorTheme(palette);
    auto& config = const_cast<ed::Config&>(ed::GetConfig());
    config.ShowGrid = settings.showGrid;
    config.SnapToGrid = settings.snapToGrid;
    config.GridSnapSize = grid_snap::clampGridSnapSize(settings.gridSnapSize);
    config.SnapModifierMode = settings.snapModifierMode;
    config.NavigateButtonIndex = settings.navigationButtonIndex;
    config.LinkStyle = settings.linkStyle;
    ed::SetCurrentEditor(prevCtx);
}

void Application::applyThemeToAllEditors() {
    const AppSettings& settings = SettingsManager::instance().getSettings();
    const theme::ThemePalette& palette = theme::getThemePalette(settings.themeName);
    theme::applyImGuiTheme(palette, m_dpiScale, settings.fontSize);

    for (auto &editor : m_editors) {
        applyThemeToEditor(editor.get());
    }
}

void Application::drawDebugWindow() {
    if (!m_showDebugWindow) return;
    int flags = ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoNav;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowMinSize, ImVec2(500, 600));
    ImGui::Begin("Debug Window", &m_showDebugWindow, flags);
    ImGui::PopStyleVar();
    ImGui::SeparatorText("General");
    auto &io = ImGui::GetIO();
    ImGui::Text("FPS: %.2f (%.2gms)", io.Framerate, io.Framerate ? 1000.0f / io.Framerate : 0.0f);
    ImGui::Text("Number of open editors: %zu", m_editors.size());
    ImGui::Text("Active editor index: %d", m_activeEditor);
    ImGui::Text("Copy buffer size: Nodes: %zu, Subgraphs: %zu, Ports: %zu, Connections: %zu",
                m_copyBuffer.nodes.size(), m_copyBuffer.subgraphs.size(),
                m_copyBuffer.ports.size(), m_copyBuffer.connections.size());
    const IconLoaderStats iconStats = IconCache::instance().getStats();
    ImGui::Text("IconCache: %zu / %zu resident, %zu missing, %zu pending, %zu in-flight, %zu ready (%s)",
                iconStats.resident_textures,
                iconStats.max_resident_textures,
                iconStats.missing_entries,
                iconStats.pending_requests,
                iconStats.in_flight_decodes,
                iconStats.ready_to_upload,
                iconStats.busy ? "busy" : "idle");

    ImGui::SeparatorText("Editor Specific");
    if (m_activeEditor != -1 && m_activeEditor < static_cast<int>(m_editors.size()) && m_editors[m_activeEditor]) {
        const DebugInfo &debugInfo = m_editors[m_activeEditor]->getDebugInfo();
        ImGui::Text(m_editors[m_activeEditor]->isFocused() ? "Focused" : "Not Focused");
        ImGui::TextWrapped("File path: %s", debugInfo.filePath.string().c_str());
        ImGui::TextWrapped("Game data path: %s", debugInfo.gameDataPath.string().c_str());
        ImGui::Text("Total nodes: %d", debugInfo.totalNodes);
        ImGui::Text("Total connections: %d", debugInfo.totalConnections);
        ImGui::Text("Total ports: %d", debugInfo.totalPorts);
        ImGui::Text("Visible nodes: %d / %d", debugInfo.visibleNodes, debugInfo.totalNodes);
        ImGui::Text("Visible connections: %d / %d", debugInfo.visibleConnections, debugInfo.totalConnections);
        ImGui::Text("Selection size: %d", debugInfo.selectionSize);
        ImGui::Text("Solver time: %.2fms", debugInfo.lastTotalSolveDurationMs);
        ImGui::Text(" - Setup time: %.2fms", debugInfo.lastSetupSolveDurationMs);
        ImGui::Text(" - Solve time: %.2fms", debugInfo.lastSolverDurationMs);
        ImGui::Text(" - Update factory time: %.2fms", debugInfo.lastUpdateFactoryDurationMs);
        ImGui::Text("Last solver status: %s", debugInfo.lastSolverStatus.c_str());
        ImGui::Text("Quadtree bounds: (%.1f, %.1f) to (%.1f, %.1f)",
                    debugInfo.quadtreeBoundsMin[0], debugInfo.quadtreeBoundsMin[1],
                    debugInfo.quadtreeBoundsMax[0], debugInfo.quadtreeBoundsMax[1]);
        ImGui::Text("View bounds: (%.1f, %.1f) to (%.1f, %.1f)",
                    debugInfo.viewBoundsMin[0], debugInfo.viewBoundsMin[1],
                    debugInfo.viewBoundsMax[0], debugInfo.viewBoundsMax[1]);
        ImGui::Text("Undo stack size: %zu", debugInfo.undoStackSize);
        ImGui::Text("Redo stack size: %zu", debugInfo.redoStackSize);
    } else {
        ImGui::Text("No active editor.");
    }
    if (ImGui::TreeNode("Notification Test")) {
        char title[64] = "System Update";
        char message[128] = "The operation completed successfully.";
        float duration = 5.0f;

        ImGui::Separator();

        if (ImGui::Button("Info")) {
            NotificationManager::instance().addNotification(title, message, NotificationType::Info, duration);
        }
        ImGui::SameLine();
        if (ImGui::Button("Success")) {
            NotificationManager::instance().addNotification(title, message, NotificationType::Success, duration);
        }
        ImGui::SameLine();
        if (ImGui::Button("Warning")) {
            NotificationManager::instance().addNotification(title, message, NotificationType::Warning, duration);
        }
        ImGui::SameLine();
        if (ImGui::Button("Error")) {
            NotificationManager::instance().addNotification(title, message, NotificationType::Error, duration);
        }
        ImGui::Separator();
        if (ImGui::Button("Test Long Text Wrapping")) {
            NotificationManager::instance().addNotification(
                "This Is A Very Long Title That Should Wrap Properly Without Hitting The Button",
                "This is a long paragraph designed to test if notification window height grows automatically. "
                "Since we fixed the width to 360px, this text should flow downward and push the next notification down.",
                NotificationType::Info,
                10.0f
            );
        }
        ImGui::Separator();
        if (ImGui::Button("Start Progress")) {
            m_debugProgressValue = 0.0f;
            m_debugProgressId = NotificationManager::instance().beginProgress(
                "Loading Demo Pack",
                "Parsing shards (0/4)...",
                "debug_progress",
                [this]() {
                    if (m_debugProgressId != 0) {
                        NotificationManager::instance().dismiss(m_debugProgressId);
                        m_debugProgressId = 0;
                    }
                });
        }
        ImGui::SameLine();
        if (ImGui::Button("+25%%") && m_debugProgressId != 0) {
            m_debugProgressValue = std::min(1.0f, m_debugProgressValue + 0.25f);
            NotificationManager::instance().updateProgress(
                m_debugProgressId, m_debugProgressValue, "Validating recipes...");
        }
        ImGui::SameLine();
        if (ImGui::Button("Complete") && m_debugProgressId != 0) {
            NotificationManager::instance().completeProgress(
                m_debugProgressId, "Demo Pack Loaded", "All recipes indexed successfully.",
                NotificationType::Success, 3.5f);
            m_debugProgressId = 0;
        }
        if (ImGui::Button("Tag Dedup Update")) {
            NotificationSpec spec;
            spec.title = "Deduplicated Notice";
            spec.message = "Updated in place without spawning a duplicate toast.";
            spec.type = NotificationType::Info;
            spec.tag = "debug_dedup_tag";
            spec.source = "Debug Window";
            NotificationManager::instance().notify(std::move(spec));
        }
        ImGui::SameLine();
        if (ImGui::Button("Action Toast")) {
            NotificationSpec spec;
            spec.title = "Action Required";
            spec.message = "Click Open Problems to jump to diagnostics.";
            spec.type = NotificationType::Warning;
            spec.durationSeconds = 8.0f;
            spec.actions.push_back(NotificationAction{
                "Open Problems",
                [this]() {
                    m_showProblems = true;
                    m_focusProblemsPanelNextFrame = true;
                },
                /*dismissOnClick=*/true,
                /*primary=*/true
            });
            NotificationManager::instance().notify(std::move(spec));
        }

        ImGui::TreePop();
    }

    ImGui::End();
}

void Application::drawMenuBar() {
    if (ImGui::BeginMainMenuBar()) {
        bool hasOpenProjects = !m_editors.empty();
        if (ImGui::BeginMenu("File")) {
            if (ImGui::MenuItem("New", "Ctrl+N")) {
                VLOG(1) << "Menu: New Project selected.";
                m_showNewProjectDialog = true; // Show dialog to create new project
            }
            if (ImGui::MenuItem("Open", "Ctrl+O")) {
                VLOG(1) << "Menu: Open Project selected.";
                m_showOpenProjectDialog = true; // Show dialog to open existing project
            }
            if (ImGui::BeginMenu("Open Recent")) {
                const auto &recentFiles = RecentFiles::instance().getFiles();
                if (recentFiles.empty()) {
                    ImGui::TextDisabled("No recent files");
                } else {
                    // Detect duplicates to determine how to display them
                    std::map<std::string, std::vector<std::filesystem::path>> stemPaths;
                    for (const auto &file : recentFiles) {
                        stemPaths[file.stem().string()].push_back(file);
                    }

                    for (size_t i = 0; i < recentFiles.size(); ++i) {
                        const auto& file = recentFiles[i];
                        std::string stem = file.stem().string();
                        std::string displayName = stem;

                        const auto& others = stemPaths[stem];
                        if (others.size() > 1) {
                            std::vector<std::filesystem::path> colliding;
                            for (const auto& other : others) {
                                if (other != file) {
                                    colliding.push_back(other);
                                }
                            }
                            std::string suffix = getDisambiguatedPathSuffix(file, colliding);
                            if (!suffix.empty()) {
                                displayName += " (" + suffix + ")";
                            }
                        }

                        bool exists = std::filesystem::exists(file);
                        if (!exists) {
                            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.6f, 0.6f, 0.6f, 1.0f));
                            displayName += " (Missing)";
                        }

                        ImGui::PushID(file.string().c_str());
                        if (ImGui::MenuItem(displayName.c_str())) {
                            if (exists) {
                                VLOG(1) << "Menu: Open Recent selected: " << file.string();
                                createNewEditor("", file, file.stem().string());
                            } else {
                                NotificationManager::instance().addToast(
                                   "File Not Found",
                                   "The file at " + file.string() + " no longer exists.",
                                   NotificationType::Warning);
                            }
                        }
                        ImGui::PopID();

                        if (!exists) {
                            ImGui::PopStyleColor();
                        }
                    }
                }
                ImGui::EndMenu();
            }
            if (ImGui::MenuItem("Reopen Last Closed Editor", "Ctrl+Shift+T")) {
                VLOG(1) << "Menu: Reopen Last Closed Editor selected.";
                reopenLastClosedEditor();
            }
            ImGui::Separator();
            if (ImGui::MenuItem("Save", "Ctrl+S", false, hasOpenProjects)) {
                VLOG(1) << "Menu: Save selected.";
                saveActiveEditor();
            }
            if (ImGui::MenuItem("Save As...", "Ctrl+Shift+S", false, hasOpenProjects)) {
                VLOG(1) << "Menu: Save As selected.";
                m_isSaveAsCopy = false;
                m_saveAsTargetEditor = (m_activeEditor >= 0 && static_cast<size_t>(m_activeEditor) < m_editors.size())
                                           ? m_editors[m_activeEditor].get() : nullptr;
                m_showSaveDialog = true;
            }
            if (ImGui::MenuItem("Save a Copy", nullptr, false, hasOpenProjects)) {
                VLOG(1) << "Menu: Save a Copy selected.";
                m_isSaveAsCopy = true;
                m_saveAsTargetEditor = (m_activeEditor >= 0 && static_cast<size_t>(m_activeEditor) < m_editors.size())
                                           ? m_editors[m_activeEditor].get() : nullptr;
                m_showSaveDialog = true;
            }
            if (ImGui::MenuItem("Save All", nullptr, false, hasOpenProjects)) {
                VLOG(1) << "Menu: Save All selected.";
                saveAll();
            }
            ImGui::Separator();
            if (ImGui::MenuItem("Migrate / Switch Game Data...", nullptr, false, hasOpenProjects)) {
                VLOG(1) << "Menu: Migrate / Switch Game Data selected.";
                openMigratePackModal();
            }
            ImGui::Separator();
            if (ImGui::MenuItem("Close Active", "Ctrl+W", false, hasOpenProjects)) {
                VLOG(1) << "Menu: Close Active Editor selected.";
                closeActiveEditor();
            }
            if (ImGui::MenuItem("Close All", nullptr, false, hasOpenProjects)) {
                VLOG(1) << "Menu: Close All Selected.";
                std::vector<int> allIndices(m_editors.size());
                std::iota(allIndices.begin(), allIndices.end(), 0);
                handleCloseEditors(allIndices);
            }
            ImGui::Separator();
            if (ImGui::MenuItem("Settings")) {
                VLOG(1) << "Menu: Settings selected.";
                m_settingsEditor.setOpen(true);
            }
            ImGui::Separator();
            if (ImGui::MenuItem("Quit", "Ctrl+Q")) {
                VLOG(1) << "Menu: Quit selected.";
                requestQuit();
            }

            ImGui::EndMenu();
        }
        if (ImGui::BeginMenu("Edit")) {
            if (ImGui::MenuItem("Undo", "Ctrl+Z", false, hasOpenProjects)) {
                VLOG(1) << "Menu: Undo selected.";
                undoActiveEditor();
            }
            if (ImGui::MenuItem("Redo", "Ctrl+Y / Ctrl+Shift+Z", false, hasOpenProjects)) {
                VLOG(1) << "Menu: Redo selected.";
                redoActiveEditor();
            }
            ImGui::Separator();
            if (ImGui::MenuItem("Cut", "Ctrl+X", false, hasOpenProjects)) {
                VLOG(1) << "Menu: Cut selected.";
                cutActiveEditor();
            }
            if (ImGui::MenuItem("Copy", "Ctrl+C", false, hasOpenProjects)) {
                VLOG(1) << "Menu: Copy selected.";
                copyActiveEditor();
            }
            if (ImGui::MenuItem("Paste", "Ctrl+V", false, hasOpenProjects)) {
                VLOG(1) << "Menu: Paste selected.";
                pasteActiveEditor(false);
            }
            if (ImGui::MenuItem("Paste Special", "Ctrl+Shift+V", false, hasOpenProjects)) {
                VLOG(1) << "Menu: Paste Special selected.";
                pasteActiveEditor(true);
            }
            if (ImGui::MenuItem("Duplicate", "Ctrl+D", false, hasOpenProjects)) {
                VLOG(1) << "Menu: Duplicate selected.";
                duplicateActiveEditor();
            }
            ImGui::Separator();
            if (ImGui::MenuItem("Select All", "Ctrl+A", false, hasOpenProjects)) {
                VLOG(1) << "Menu: Select All selected.";
                selectAllActiveEditor();
            }
            if (ImGui::MenuItem("Mute / Unmute Selected", "M", false, hasOpenProjects)) {
                VLOG(1) << "Menu: Mute / Unmute Selected selected.";
                toggleMuteActiveEditor();
            }
            ImGui::Separator();
            const FactoryNodeEditor* editEd = getActiveEditor();
            const size_t editSelCount = editEd
                ? (editEd->getSelectedNodeIds().size() +
                   editEd->getSelectedSubgraphIds().size() +
                   editEd->getSelectedPortalIds().size())
                : 0u;
            if (ImGui::MenuItem("Auto-Arrange Selection", "Ctrl+L", false, hasOpenProjects && editSelCount >= 2)) {
                VLOG(1) << "Menu: Auto-Arrange Selection selected.";
                autoArrangeActiveEditor(/*wholeCanvasOnly=*/false);
            }
            if (ImGui::MenuItem("Auto-Arrange Whole Canvas", "Ctrl+Shift+L", false, hasOpenProjects)) {
                VLOG(1) << "Menu: Auto-Arrange Whole Canvas selected.";
                autoArrangeActiveEditor(/*wholeCanvasOnly=*/true);
            }
            ImGui::Separator();
            if (ImGui::MenuItem("New Subgraph", nullptr, false, hasOpenProjects)) {
                VLOG(1) << "Menu: New Subgraph selected.";
                createNewSubgraphActiveEditor();
            }
            if (ImGui::MenuItem("Group into Subgraph", "Ctrl+G", false, hasOpenProjects)) {
                VLOG(1) << "Menu: Group into Subgraph selected.";
                groupSelectedActiveEditor();
            }
            if (ImGui::MenuItem("Ungroup Subgraph", "Ctrl+Shift+G", false, hasOpenProjects)) {
                VLOG(1) << "Menu: Ungroup Subgraph selected.";
                ungroupSelectedActiveEditor();
            }
            ImGui::Separator();
            if (ImGui::MenuItem("Find Node...", "Ctrl+F", false, hasOpenProjects)) {
                VLOG(1) << "Menu: Find Node selected.";
                m_showExplorer = true;
                m_focusExplorerSearchNextFrame = true;
            }
            ImGui::EndMenu();
        }
        if (ImGui::BeginMenu("View")) {
            ImGui::MenuItem("Inspector", nullptr, &m_showInspector);
            ImGui::MenuItem("Totals & Balance", nullptr, &m_showTotals);
            ImGui::MenuItem("Project Globals", nullptr, &m_showGlobals);
            if (ImGui::MenuItem("Graph Explorer", "Ctrl+F", &m_showExplorer)) {
                if (m_showExplorer) {
                    m_focusExplorerSearchNextFrame = true;
                }
            }
            if (ImGui::MenuItem("Problems", nullptr, &m_showProblems)) {
                if (m_showProblems) {
                    m_focusProblemsPanelNextFrame = true;
                }
            }
            if (ImGui::MenuItem("Generator", nullptr, &m_showGenerator)) {
                if (m_showGenerator) {
                    m_focusGeneratorPanelNextFrame = true;
                }
            }
            if (FactoryNodeEditor* activeEd = getActiveEditor();
                activeEd && activeEd->getGraph() && !activeEd->getGraph()->getGameData().panels.empty()) {
                const auto& gd = activeEd->getGraph()->getGameData();
                bool drewSeparator = false;
                for (size_t pi = 0; pi < gd.panels.size(); ++pi) {
                    if (!activeEd->isCustomPanelVisible(pi)) {
                        continue;
                    }
                    if (!drewSeparator) {
                        ImGui::Separator();
                        drewSeparator = true;
                    }
                    const auto& panel = gd.panels[pi];
                    bool open = isPackPanelOpen(gd.game.id, panel);
                    const std::string menuLabel = (panel.title.empty() ? panel.id : panel.title) +
                                                  "###view_pack_panel_" + panel.id;
                    if (ImGui::MenuItem(menuLabel.c_str(), nullptr, &open)) {
                        setPackPanelOpen(gd.game.id, panel.id, open);
                    }
                }
            }
            ImGui::Separator();
            if (ImGui::MenuItem("Show Flow", "Z", false, hasOpenProjects)) {
                VLOG(1) << "Menu: Show Flow selected.";
                showFlowActiveEditor();
            }
            if (ImGui::MenuItem("Fit View", "F", false, hasOpenProjects)) {
                VLOG(1) << "Menu: Fit View selected.";
                fitViewActiveEditor();
            }
            if (ImGui::MenuItem("Fit Selection", "Shift+F", false, hasOpenProjects)) {
                VLOG(1) << "Menu: Fit Selection selected.";
                fitSelectionActiveEditor();
            }
            if (ImGui::MenuItem("Reset Zoom (100%)", "Ctrl+0", false, hasOpenProjects)) {
                VLOG(1) << "Menu: Reset Zoom selected.";
                resetZoomActiveEditor();
            }
            ImGui::Separator();
            FactoryNodeEditor* navEd = getActiveEditor();
            const bool canStepOut = (navEd != nullptr && navEd->getActiveSubgraphId() != kRootSubgraphId);
            const bool canGoBack = (navEd != nullptr && navEd->canNavigateBack());
            const bool canGoForward = (navEd != nullptr && navEd->canNavigateForward());
            if (ImGui::MenuItem("Step Out to Parent", "Q", false, canStepOut)) {
                VLOG(1) << "Menu: Step Out to Parent selected.";
                stepOutActiveEditor();
            }
            if (ImGui::MenuItem("Navigate Back", "Alt+Left", false, canGoBack)) {
                VLOG(1) << "Menu: Navigate Back selected.";
                navigateBackActiveEditor();
            }
            if (ImGui::MenuItem("Navigate Forward", "Alt+Right", false, canGoForward)) {
                VLOG(1) << "Menu: Navigate Forward selected.";
                navigateForwardActiveEditor();
            }
            ImGui::Separator();
            const AppSettings& viewSettings = SettingsManager::instance().getSettings();
            bool gridVal = viewSettings.showGrid;
            if (ImGui::MenuItem("Show Grid", nullptr, &gridVal)) {
                AppSettings updated = viewSettings;
                updated.showGrid = gridVal;
                SettingsManager::instance().setSettings(updated);
                SettingsManager::instance().save();
            }
            bool snapVal = viewSettings.snapToGrid;
            const char* snapShortcut = (viewSettings.snapModifierMode == SnapModifierMode::TapToggle) ? "Alt" : nullptr;
            if (ImGui::MenuItem("Snap to Grid", snapShortcut, &snapVal)) {
                AppSettings updated = viewSettings;
                updated.snapToGrid = snapVal;
                SettingsManager::instance().setSettings(updated);
                SettingsManager::instance().save();
            }
            if (ImGui::BeginMenu("Node Density")) {
                const NodeDensity options[] = { NodeDensity::Minimal, NodeDensity::Default, NodeDensity::Detailed };
                for (NodeDensity d : options) {
                    const bool sel = (viewSettings.nodeDensity == d);
                    if (ImGui::MenuItem(nodeDensityDisplayLabel(d), nullptr, sel) && !sel) {
                        AppSettings updated = viewSettings;
                        updated.nodeDensity = d;
                        SettingsManager::instance().setSettings(updated);
                        SettingsManager::instance().save();
                    }
                }
                ImGui::EndMenu();
            }
            if (ImGui::BeginMenu("Link Style")) {
                const LinkStyle styles[] = { LinkStyle::Bezier, LinkStyle::Straight, LinkStyle::RightAngle };
                for (LinkStyle s : styles) {
                    const bool sel = (viewSettings.linkStyle == s);
                    if (ImGui::MenuItem(linkStyleDisplayLabel(s), nullptr, sel) && !sel) {
                        AppSettings updated = viewSettings;
                        updated.linkStyle = s;
                        SettingsManager::instance().setSettings(updated);
                        SettingsManager::instance().save();
                    }
                }
                ImGui::EndMenu();
            }
            ImGui::EndMenu();
        }
        if (ImGui::BeginMenu("Window")) {
            if (ImGui::MenuItem("Reset Window Layout")) {
                VLOG(1) << "Menu: Reset Window Layout selected.";
                resetWindowLayout();
            }
            ImGui::EndMenu();
        }
        if (ImGui::BeginMenu("Help")) {
            if (ImGui::MenuItem("Keyboard Shortcuts", "Ctrl+/")) {
                VLOG(1) << "Menu: Keyboard Shortcuts selected.";
                m_showShortcutsModal = true;
            }
            ImGui::EndMenu();
        }
        ImGui::EndMainMenuBar();
    }
}

void Application::handleShortcuts() {
    // Handle keyboard shortcuts split into Global / Active-Project / Canvas-Only scopes (REV-1, REV-9).
    ImGuiIO &io = ImGui::GetIO();
    FactoryNodeEditor* activeEd = getActiveEditor();
    const bool hasActiveProject = (activeEd != nullptr);
    const bool canvasFocused = hasActiveProject && activeEd->isFocused();

    if (ImGui::IsKeyPressed(ImGuiKey_Escape)) {
        if (hasActiveProject && activeEd->isGeneratorStampActive()) {
            VLOG(1) << "Escape key pressed, cancelling Generator stamp mode.";
            activeEd->cancelGeneratorStamp();
        } else {
            VLOG(1) << "Escape key pressed, closing dialogs.";
            m_showNewProjectDialog = false;
            m_showShortcutsModal = false;
        }
    }
    if (ImGui::IsKeyPressed(ImGuiKey_F3) && !io.WantTextInput) {
        VLOG(1) << "F3 key pressed, toggling debug window.";
        m_showDebugWindow = !m_showDebugWindow;
    }

    // Update Alt snap modifier state machine (REV-7): clean Alt tap toggles snapToGrid in TapToggle mode
    // while ignoring Alt+Click, Alt+Drag, chorded keys, popups, text inputs, and OS focus loss.
    {
        const AppSettings& snapSettings = SettingsManager::instance().getSettings();
        const bool altDown = io.KeyAlt ||
                             ImGui::IsKeyDown(ImGuiKey_LeftAlt) ||
                             ImGui::IsKeyDown(ImGuiKey_RightAlt);
        const bool altPressed = ImGui::IsKeyPressed(ImGuiKey_LeftAlt, /*repeat=*/false) ||
                                ImGui::IsKeyPressed(ImGuiKey_RightAlt, /*repeat=*/false);
        bool anyMouseDown = ImGui::IsAnyMouseDown();
        for (int b = 0; b < ImGuiMouseButton_COUNT && !anyMouseDown; ++b) {
            if (ImGui::IsMouseClicked(b) || ImGui::IsMouseReleased(b)) {
                anyMouseDown = true;
            }
        }
        bool anyOtherKeyDown = io.KeyCtrl || io.KeyShift || io.KeySuper ||
                               io.MouseWheel != 0.0f || io.MouseWheelH != 0.0f;
        if (!anyOtherKeyDown && (altDown || altPressed || m_snapModifierState.prevAltDown)) {
            for (int k = ImGuiKey_NamedKey_BEGIN; k < ImGuiKey_MouseLeft; ++k) {
                const ImGuiKey key = static_cast<ImGuiKey>(k);
                if (key == ImGuiKey_LeftAlt || key == ImGuiKey_RightAlt) {
                    continue;
                }
                if (ImGui::IsKeyDown(key) ||
                    ImGui::IsKeyPressed(key, /*repeat=*/false) ||
                    ImGui::IsKeyReleased(key)) {
                    anyOtherKeyDown = true;
                    break;
                }
            }
        }
        const bool snapEligible = canvasFocused &&
                                  !io.WantTextInput &&
                                  !io.AppFocusLost &&
                                  !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId) &&
                                  !m_showNewProjectDialog &&
                                  !m_showOpenProjectDialog &&
                                  !m_showSaveDialog &&
                                  !m_showShortcutsModal &&
                                  !m_showUnsavedChangesDialog;
        grid_snap::SnapModifierInput snapInput;
        snapInput.mode = snapSettings.snapModifierMode;
        snapInput.eligible = snapEligible;
        snapInput.altDown = altDown;
        snapInput.altPressedThisFrame = altPressed;
        snapInput.anyMouseDown = anyMouseDown;
        snapInput.anyOtherKeyDown = anyOtherKeyDown;

        const grid_snap::SnapModifierResult snapRes =
            grid_snap::updateSnapModifierState(m_snapModifierState, snapInput, snapSettings.snapToGrid);
        if (snapRes.toggledSnap) {
            AppSettings updated = snapSettings;
            updated.snapToGrid = !updated.snapToGrid;
            SettingsManager::instance().setSettings(updated);
            SettingsManager::instance().save();
            m_currentSnapToGrid = updated.snapToGrid;
            for (auto& editor : m_editors) {
                if (editor) {
                    ed::SetCurrentEditor(editor->getContext());
                    auto& config = const_cast<ed::Config&>(ed::GetConfig());
                    config.SnapToGrid = updated.snapToGrid;
                    ed::SetCurrentEditor(nullptr);
                }
            }
            VLOG(1) << "Alt tap toggled Snap to Grid -> " << (updated.snapToGrid ? "ON" : "OFF");
        }
    }

    const bool anyModalOpen =
        m_showNewProjectDialog || m_showOpenProjectDialog ||
        m_showSaveDialog || m_showShortcutsModal ||
        m_showUnsavedChangesDialog || m_showFileAlreadyOpenPopup;
    const bool anyPopupOpen = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId);
    const bool editorOverlayOpen =
        hasActiveProject &&
        (activeEd->isRecipePickerOpen() ||
         activeEd->isSubgraphPortChooserOpen() ||
         activeEd->isProxyPinPopoverOpen() ||
         activeEd->isRenameSubgraphPopupOpen());
    const bool historyNavAllowed =
        hasActiveProject && !io.WantTextInput && !anyModalOpen && !anyPopupOpen && !editorOverlayOpen;
    const bool canvasNavAllowed = canvasFocused && historyNavAllowed;

    // Browser-style Back/Forward subgraph navigation (works anywhere in active project window, §7.4)
    if (historyNavAllowed) {
        if (ImGui::IsMouseClicked(3) ||
            (io.KeyAlt && !io.KeyCtrl && !io.KeyShift &&
             ImGui::IsKeyPressed(ImGuiKey_LeftArrow, /*repeat=*/false))) {
            VLOG(1) << "Shortcut: Navigate Back triggered.";
            navigateBackActiveEditor();
        } else if (ImGui::IsMouseClicked(4) ||
                   (io.KeyAlt && !io.KeyCtrl && !io.KeyShift &&
                    ImGui::IsKeyPressed(ImGuiKey_RightArrow, /*repeat=*/false))) {
            VLOG(1) << "Shortcut: Navigate Forward triggered.";
            navigateForwardActiveEditor();
        }
    }

    if (io.KeyCtrl) {
        // --- Global shortcuts ---
        if (!io.KeyAlt && ImGui::IsKeyPressed(ImGuiKey_Slash)) {
            VLOG(1) << "Shortcut: Ctrl+/ pressed, toggling Keyboard Shortcuts modal.";
            m_showShortcutsModal = !m_showShortcutsModal;
            return;
        }
        if (ImGui::IsKeyPressed(ImGuiKey_N)) {
            VLOG(1) << "Shortcut: Ctrl+N pressed, opening New Project dialog.";
            m_showNewProjectDialog = true;
        }
        if (ImGui::IsKeyPressed(ImGuiKey_O)) {
            VLOG(1) << "Shortcut: Ctrl+O pressed, opening Open Project dialog.";
            m_showOpenProjectDialog = true;
        }
        if (ImGui::IsKeyPressed(ImGuiKey_Q)) {
            VLOG(1) << "Shortcut: Ctrl+Q pressed, quitting application.";
            requestQuit();
        }
        if (io.KeyShift) {
            if (ImGui::IsKeyPressed(ImGuiKey_T)) {
                VLOG(1) << "Shortcut: Ctrl+Shift+T pressed, reopening last closed editor.";
                reopenLastClosedEditor();
            }
        }

        // --- Active-Project shortcuts (active in canvas AND inside dockable panels) ---
        if (hasActiveProject) {
            if (ImGui::IsKeyPressed(ImGuiKey_W)) {
                VLOG(1) << "Shortcut: Ctrl+W pressed, closing active editor.";
                closeActiveEditor();
            }
            if (ImGui::IsKeyPressed(ImGuiKey_S)) {
                if (io.KeyShift) {
                    VLOG(1) << "Shortcut: Ctrl+Shift+S pressed, opening Save As dialog.";
                    m_isSaveAsCopy = false;
                    m_saveAsTargetEditor = activeEd;
                    m_showSaveDialog = true;
                } else {
                    VLOG(1) << "Shortcut: Ctrl+S pressed, saving active editor.";
                    saveActiveEditor();
                }
            }
            if (ImGui::IsKeyPressed(ImGuiKey_F)) {
                VLOG(1) << "Shortcut: Ctrl+F pressed, focusing Graph Explorer search.";
                m_showExplorer = true;
                m_focusExplorerSearchNextFrame = true;
            }
            if (!io.WantTextInput) {
                if (ImGui::IsKeyPressed(ImGuiKey_Y)) {
                    VLOG(1) << "Shortcut: Ctrl+Y pressed, redoing in active editor.";
                    redoActiveEditor();
                }
                if (ImGui::IsKeyPressed(ImGuiKey_Z)) {
                    if (io.KeyShift) {
                        VLOG(1) << "Shortcut: Ctrl+Shift+Z pressed, redoing in active editor.";
                        redoActiveEditor();
                    } else {
                        VLOG(1) << "Shortcut: Ctrl+Z pressed, undoing in active editor.";
                        undoActiveEditor();
                    }
                }
            }
        }

        // --- Canvas-Only Ctrl shortcuts ---
        if (canvasFocused && !io.WantTextInput) {
            if (ImGui::IsKeyPressed(ImGuiKey_X)) {
                VLOG(1) << "Shortcut: Ctrl+X pressed, cutting in active editor.";
                cutActiveEditor();
            }
            if (ImGui::IsKeyPressed(ImGuiKey_C)) {
                VLOG(1) << "Shortcut: Ctrl+C pressed, copying in active editor.";
                copyActiveEditor();
            }
            if (ImGui::IsKeyPressed(ImGuiKey_V)) {
                VLOG(1) << "Shortcut: Ctrl+V " << (io.KeyShift ? "(Special)" : "") << " pressed, pasting in active editor.";
                pasteActiveEditor(io.KeyShift);
            }
            if (ImGui::IsKeyPressed(ImGuiKey_D)) {
                VLOG(1) << "Shortcut: Ctrl+D pressed, duplicating selection in active editor.";
                duplicateActiveEditor();
            }
            if (ImGui::IsKeyPressed(ImGuiKey_A)) {
                VLOG(1) << "Shortcut: Ctrl+A pressed, selecting all in active editor.";
                selectAllActiveEditor();
            }
            if (ImGui::IsKeyPressed(ImGuiKey_G) &&
                !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId)) {
                if (io.KeyShift) {
                    VLOG(1) << "Shortcut: Ctrl+Shift+G pressed, ungrouping selected subgraphs.";
                    ungroupSelectedActiveEditor();
                } else {
                    VLOG(1) << "Shortcut: Ctrl+G pressed, grouping selection into subgraph.";
                    groupSelectedActiveEditor();
                }
            }
            if (ImGui::IsKeyPressed(ImGuiKey_L) &&
                !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId)) {
                if (io.KeyShift) {
                    VLOG(1) << "Shortcut: Ctrl+Shift+L pressed, auto-arranging whole canvas.";
                    autoArrangeActiveEditor(/*wholeCanvasOnly=*/true);
                } else {
                    VLOG(1) << "Shortcut: Ctrl+L pressed, auto-arranging selection or canvas.";
                    autoArrangeActiveEditor(/*wholeCanvasOnly=*/false);
                }
            }
            if (ImGui::IsKeyPressed(ImGuiKey_0) || ImGui::IsKeyPressed(ImGuiKey_Keypad0)) {
                VLOG(1) << "Shortcut: Ctrl+0 pressed, resetting zoom to 100% in active editor.";
                resetZoomActiveEditor();
            }
        }
    } else {
        // --- Canvas-Only unmodified / Shift shortcuts ---
        if (canvasFocused && !io.WantTextInput) {
            if (ImGui::IsKeyPressed(ImGuiKey_F)) {
                if (io.KeyShift) {
                    VLOG(1) << "Shift+F pressed, fitting selection in active editor.";
                    fitSelectionActiveEditor();
                } else {
                    VLOG(1) << "F Key pressed, fitting view in active editor.";
                    fitViewActiveEditor();
                }
            }
            if (ImGui::IsKeyPressed(ImGuiKey_Z)) {
                VLOG(1) << "Z Key pressed. Showing flow in active editor.";
                showFlowActiveEditor();
            }
            if (ImGui::IsKeyPressed(ImGuiKey_M) &&
                !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId)) {
                VLOG(1) << "M Key pressed. Toggling mute on selected nodes in active editor.";
                toggleMuteActiveEditor();
            }
        }
        // --- Canvas-Only Subgraph Navigation shortcuts (E/Enter, Q/Backspace/Alt+Up, §7.4) ---
        if (canvasNavAllowed) {
            if (!io.KeyAlt && !io.KeyShift) {
                if (ImGui::IsKeyPressed(ImGuiKey_E, /*repeat=*/false)) {
                    VLOG(1) << "E Key pressed. Stepping into hovered/selected subgraph or jumping portal.";
                    stepInActiveEditor(/*allowHovered=*/true, /*allowSelected=*/true);
                } else if (ImGui::IsKeyPressed(ImGuiKey_Enter, /*repeat=*/false) ||
                           ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, /*repeat=*/false)) {
                    VLOG(1) << "Enter Key pressed. Stepping into selected subgraph or jumping portal.";
                    stepInActiveEditor(/*allowHovered=*/false, /*allowSelected=*/true);
                } else if (ImGui::IsKeyPressed(ImGuiKey_Q, /*repeat=*/false) ||
                           ImGui::IsKeyPressed(ImGuiKey_Backspace, /*repeat=*/false)) {
                    VLOG(1) << "Q/Backspace pressed. Stepping out to parent subgraph.";
                    stepOutActiveEditor();
                } else if (ImGui::IsKeyPressed(ImGuiKey_F2, /*repeat=*/false)) {
                    if (activeEd->getSelectedSubgraphIds().size() == 1 &&
                        activeEd->getSelectedNodeIds().empty() &&
                        activeEd->getSelectedPortalIds().empty()) {
                        const uint64_t sgId = activeEd->getSelectedSubgraphIds()[0];
                        VLOG(1) << "F2 pressed. Renaming selected subgraph " << sgId;
                        if (m_showInspector) {
                            m_focusInspectorPanelNextFrame = true;
                            activeEd->requestFocusSubgraphNameInput();
                        } else {
                            activeEd->openRenameSubgraphPopup(sgId);
                        }
                    }
                }
            } else if (io.KeyAlt && !io.KeyShift &&
                       ImGui::IsKeyPressed(ImGuiKey_UpArrow, /*repeat=*/false)) {
                VLOG(1) << "Alt+Up pressed. Stepping out to parent subgraph.";
                stepOutActiveEditor();
            }
        }
    }
}

void Application::drawNewProjectDialog() {
    if (!m_showNewProjectDialog) return;

    constexpr const char* kProjectExtension = ".fpp";
    static char projectNameBuf[128] = "";
    static char locationBuf[512] = "";
    static int selectedGameDataFile = -1;

    ImGui::SetNextWindowSize(ImVec2(800, 650), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin("New Project", &m_showNewProjectDialog,
                       ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoDocking)) {
        ImGui::End();
        return;
    }

    if (ImGui::IsWindowAppearing()) {
        syncIconCacheWithSettings(/*forceRescan=*/true, /*invalidatePackCache=*/false);

        selectedGameDataFile = m_cachedGameDataPackages.empty() ? -1 : 0;

        std::string defaultName = generateDefaultEditorName();
        std::strncpy(projectNameBuf, defaultName.c_str(), sizeof(projectNameBuf));
        projectNameBuf[sizeof(projectNameBuf) - 1] = '\0';

        std::filesystem::path defaultLocation = SettingsManager::instance().getSettings().defaultProjectPath;
        std::strncpy(locationBuf, defaultLocation.string().c_str(), sizeof(locationBuf));
        locationBuf[sizeof(locationBuf) - 1] = '\0';

        std::lock_guard<std::mutex> lock(m_dirDialogState->mutex);
        m_dirDialogState->resultPath.clear();
        m_dirDialogState->errorMessage.clear();
        m_dirDialogState->hasError = false;
        m_dirDialogState->isCancelled = false;

        VLOG(2) << "New Project dialog initialized.";
    }

    {
        std::unique_lock<std::mutex> lock(m_dirDialogState->mutex);

        if (!m_dirDialogState->isRunning) {
            // 1. Handle Path Result
            if (!m_dirDialogState->resultPath.empty()) {
                std::strncpy(locationBuf, m_dirDialogState->resultPath.c_str(), sizeof(locationBuf) - 1);
                locationBuf[sizeof(locationBuf) - 1] = '\0';
                m_dirDialogState->resultPath.clear();
                LOG(INFO) << "New Project: Selected location: " << locationBuf;
            }

            // 2. Handle Error
            if (m_dirDialogState->hasError) {
                std::string msg = m_dirDialogState->errorMessage;
                m_dirDialogState->hasError = false;
                m_dirDialogState->errorMessage.clear();

                lock.unlock();

                NotificationManager::instance().addToast("Error", msg, NotificationType::Error, 5.0f);
            }

            // 3. Handle Cancellation (reset flag)
            if (m_dirDialogState->isCancelled) {
                m_dirDialogState->isCancelled = false;
            }
        }
    }

    // --- Header ---
    ImGui::TextWrapped("Create a new project. The project filename will be <name>%s", kProjectExtension);
    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    // --- Name & Location ---
    ImGui::PushItemWidth(-1); // full width inputs
    ImGui::Text("Project name (filename without extension):");
    if (ImGui::InputText("##projname", projectNameBuf, sizeof(projectNameBuf))) {
        std::string s(projectNameBuf);
        size_t pos = s.find_last_of("/\\");
        if (pos != std::string::npos) s = s.substr(pos + 1);
        if (s.size() > std::strlen(kProjectExtension) &&
            s.compare(s.size() - std::strlen(kProjectExtension), std::strlen(kProjectExtension), kProjectExtension) == 0) {
            s.resize(s.size() - std::strlen(kProjectExtension));
        }
        s.erase(std::remove_if(s.begin(), s.end(), [](char c){ return c == '/' || c == '\\' || c == ':'; }), s.end());
        std::strncpy(projectNameBuf, s.c_str(), sizeof(projectNameBuf));
        projectNameBuf[sizeof(projectNameBuf) - 1] = '\0';
    }
    ImGui::PopItemWidth();

    ImGui::Spacing();
    ImGui::Text("Location (folder):");
    ImGui::SameLine();

    ImGui::BeginGroup();
    float totalWidth = ImGui::GetContentRegionAvail().x;
    float buttonWidth = 60.0f;
    float spacing = ImGui::GetStyle().ItemSpacing.x;
    float inputWidth = totalWidth - buttonWidth - spacing;

    ImGui::PushItemWidth(inputWidth);
    ImGui::InputText("##location", locationBuf, sizeof(locationBuf));
    ImGui::PopItemWidth();
    ImGui::SameLine();
    if (ImGui::Button("Browse...", ImVec2(buttonWidth, 0))) {
        std::lock_guard<std::mutex> lock(m_dirDialogState->mutex);
        if (!m_dirDialogState->isRunning) {
            VLOG(1) << "New Project: Browse for location button clicked.";
            m_dirDialogState->isRunning = true;
            m_dirDialogState->isCancelled = false;
            m_dirDialogState->hasError = false;

            auto state = m_dirDialogState;
            auto alive = m_appAlive;
            std::thread([state, alive]() {
                nfdu8char_t *outPath = nullptr;
                nfdpickfolderu8args_t args = {0};
                nfdresult_t result = NFD_PickFolderU8_With(&outPath, &args);

                if (alive && !alive->load()) {
                    if (result == NFD_OKAY && outPath) {
                        NFD_FreePathU8(outPath);
                    }
                    std::lock_guard<std::mutex> threadLock(state->mutex);
                    state->isRunning = false;
                    return;
                }

                std::lock_guard<std::mutex> threadLock(state->mutex);
                if (result == NFD_OKAY && outPath) {
                    state->resultPath = outPath;
                    NFD_FreePathU8(outPath);
                } else if (result == NFD_CANCEL) {
                    state->isCancelled = true;
                } else {
                    state->hasError = true;
                    state->errorMessage = "An error occurred while opening the directory selection dialog.";
                    LOG(ERROR) << "New Project: File dialog error.";
                }
                state->isRunning = false;
            }).detach();
        }
    }
    ImGui::EndGroup();

    std::filesystem::path locationPath = std::filesystem::path(std::string(locationBuf));
    std::string projectNameStr = projectNameBuf;
    std::filesystem::path fullPath;
    if (!projectNameStr.empty()) {
        fullPath = locationPath / (projectNameStr + kProjectExtension);
    } else {
        fullPath = locationPath;
    }

    ImGui::Spacing();
    ImGui::TextDisabled("Full project path:");
    ImGui::SameLine();
    ImGui::TextWrapped("%s", fullPath.string().c_str());

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    // --- Game configuration list ---
    ImGui::Text("Select Game Configuration:");
    ImGui::BeginChild("GameSelection", ImVec2(0, 180), true);

    if (m_cachedGameDataPackages.empty()) {
        ImGui::TextDisabled("No game data found.");
        ImGui::TextWrapped("Searched: %s", pathToUtf8(m_currentGameDataPath).c_str());
        ImGui::TextWrapped("Place packs there, launch with --game_data_dir=<path>, or set Game Data Path in Settings.");
        selectedGameDataFile = -1;
    } else {
        // Helper structs for sorting
        struct FoldableGroup {
            std::string gameName;
            std::vector<std::pair<std::string, int>> items; // {dataName, originalIndex}
        };

        struct SelectableItem {
            std::string gameName;
            std::string dataName;
            int originalIndex;
        };

        // Group packages
        std::map<std::string, std::vector<std::pair<std::string, int>>> groupedMap;
        for (int i = 0; i < static_cast<int>(m_cachedGameDataPackages.size()); ++i) {
            const auto& pkg = m_cachedGameDataPackages[i];
            groupedMap[pkg.gameName].push_back({pkg.dataName, i});
        }

        std::vector<FoldableGroup> foldableGroups;
        std::vector<SelectableItem> selectableItems;

        for (const auto& pair : groupedMap) {
            if (pair.second.size() == 1) {
                selectableItems.push_back({pair.first, pair.second[0].first, pair.second[0].second});
            } else {
                foldableGroups.push_back({pair.first, pair.second});
            }
        }

        // Render Groups
        for (const auto& group : foldableGroups) {
            if (ImGui::TreeNode(group.gameName.c_str())) {
                for (const auto& item : group.items) {
                    bool isSelected = (selectedGameDataFile == item.second);
                    if (ImGui::Selectable(item.first.c_str(), isSelected)) {
                        selectedGameDataFile = item.second;
                    }
                    if (isSelected) ImGui::SetItemDefaultFocus();
                }
                ImGui::TreePop();
            }
        }

        if (!foldableGroups.empty() && !selectableItems.empty()) ImGui::Separator();

        // Render Items
        for (const auto& item : selectableItems) {
            std::string displayName = item.gameName + " - " + item.dataName;
            bool isSelected = (selectedGameDataFile == item.originalIndex);
            if (ImGui::Selectable(displayName.c_str(), isSelected)) {
                selectedGameDataFile = item.originalIndex;
            }
            if (isSelected) {
                ImGui::SetItemDefaultFocus();
            }
        }
    }
    ImGui::EndChild();

    ImGui::Spacing();

    // Validation
    bool nameEmpty = projectNameStr.empty();
    bool fileAlreadyOpen = !fullPath.empty() && isCanonicalPathOpenOrLoading(fullPath);

    bool projectExists = false;
    if (!fullPath.empty()) {
        try { projectExists = std::filesystem::exists(fullPath); } catch (...) {}
    }

    // Buttons
    ImGui::BeginGroup();
    ImGui::BeginDisabled(nameEmpty || fileAlreadyOpen || projectExists || selectedGameDataFile == -1);
    if (ImGui::Button("Create", ImVec2(120, 0))) {
        LOG(INFO) << "New Project: Creating new project: " << fullPath.string();
        // Ensure project directory exists
        std::error_code dirEc;
        std::filesystem::create_directories(locationPath, dirEc);

        if (selectedGameDataFile >= 0 && selectedGameDataFile < static_cast<int>(m_cachedGameDataPackages.size())) {
            const auto& pkg = m_cachedGameDataPackages.at(selectedGameDataFile);
            std::filesystem::path selectedGameData;
            dirEc.clear();
            if (pkg.dataFilePath.is_absolute() || (std::filesystem::exists(pkg.dataFilePath, dirEc) && !dirEc)) {
                selectedGameData = pkg.dataFilePath;
            } else {
                selectedGameData = SettingsManager::instance().getSettings().gameDataPath / pkg.dataFilePath;
            }

            createNewEditor(selectedGameData, fullPath, projectNameStr);
        }
        m_showNewProjectDialog = false;
    }
    ImGui::EndDisabled();

    ImGui::SameLine();
    if (ImGui::Button("Cancel", ImVec2(120, 0))) {
        VLOG(1) << "New Project: Cancelled by user.";
        m_showNewProjectDialog = false;
    }
    ImGui::EndGroup();

    // Error Messages
    if (nameEmpty) {
        ImGui::Spacing();
        ImGui::TextColored(ImVec4(1, 0.4f, 0.4f, 1), "Project name cannot be empty.");
    } else if (fileAlreadyOpen) {
        ImGui::Spacing();
        ImGui::TextColored(ImVec4(1, 0.2f, 0.2f, 1), "An editor for this project file is already open.");
    }
    if (projectExists) {
        ImGui::Spacing();
        ImGui::TextColored(ImVec4(1, 0.2f, 0.2f, 1), "A project file already exists at this location.");
    }
    if (selectedGameDataFile == -1) {
        ImGui::Spacing();
        ImGui::TextColored(ImVec4(1, 0.2f, 0.2f, 1), "Please select a game configuration file.");
    }

    ImGui::End();
}

void Application::drawOpenProjectDialog() {
    if (!m_showOpenProjectDialog) return;

    {
        std::unique_lock<std::mutex> lock(m_openDialogState->mutex);

        if (!m_openDialogState->isRunning) {
            // 1. Handle Success
            if (!m_openDialogState->resultPath.empty()) {
                std::string path = m_openDialogState->resultPath;
                m_openDialogState->resultPath.clear();

                lock.unlock();

                std::string projectName = std::filesystem::path(path).stem().string();
                createNewEditor(std::filesystem::path(), path, projectName);
                m_showOpenProjectDialog = false;
                return;
            }

            // 2. Handle Error
            if (m_openDialogState->hasError) {
                std::string msg = m_openDialogState->errorMessage;
                m_openDialogState->hasError = false;
                m_openDialogState->errorMessage.clear();

                lock.unlock();
                NotificationManager::instance().addToast("Error", msg, NotificationType::Error);
                m_showOpenProjectDialog = false;
                return;
            }

            // 3. Handle Cancel
            if (m_openDialogState->isCancelled) {
                m_showOpenProjectDialog = false;
                m_openDialogState->isCancelled = false;
                return;
            }
        }
    }

    bool shouldStart = false;
    {
        std::lock_guard<std::mutex> lock(m_openDialogState->mutex);
        if (!m_openDialogState->isRunning && m_openDialogState->resultPath.empty() && !m_openDialogState->isCancelled && !m_openDialogState->hasError) {
            shouldStart = true;
        }
    }

    if (shouldStart) {
        VLOG(2) << "Opening native file dialog for project selection.";

        {
            std::lock_guard<std::mutex> lock(m_openDialogState->mutex);
            m_openDialogState->isRunning = true;
            m_openDialogState->isCancelled = false;
            m_openDialogState->hasError = false;
        }

        auto state = m_openDialogState;
        auto alive = m_appAlive;
        std::thread([state, alive]() {
            nfdu8char_t *outPath = nullptr;
            nfdopendialogu8args_t args = {0};
            nfdu8filteritem_t filters[1] = { { "Factory Planner Project", "fpp" } };
            args.filterList = filters;
            args.filterCount = 1;

            nfdresult_t result = NFD_OpenDialogU8_With(&outPath, &args);

            if (alive && !alive->load()) {
                if (result == NFD_OKAY && outPath) {
                    NFD_FreePathU8(outPath);
                }
                std::lock_guard<std::mutex> threadLock(state->mutex);
                state->isRunning = false;
                return;
            }

            std::lock_guard<std::mutex> lock(state->mutex);
            if (result == NFD_OKAY && outPath) {
                state->resultPath = outPath;
                NFD_FreePathU8(outPath);
            } else if (result == NFD_CANCEL) {
                state->isCancelled = true;
            } else {
                state->hasError = true;
                state->errorMessage = "An error occurred while trying to open the file dialog.";
                LOG(ERROR) << "Open dialog error.";
            }

            state->isRunning = false;
        }).detach();
    }
}

void Application::drawSaveAsDialog() {
    if (!m_showSaveDialog) return;
    if (m_editors.empty()) {
        std::lock_guard<std::mutex> lock(m_saveDialogState->mutex);
        m_saveDialogState->resultPath.clear();
        m_showSaveDialog = false;
        m_isSaveAsCopy = false;
        m_saveAsTargetEditor = nullptr;
        return;
    }
    {
        std::unique_lock<std::mutex> lock(m_saveDialogState->mutex);

        if (!m_saveDialogState->isRunning) {
            // 1. Handle Success
            if (!m_saveDialogState->resultPath.empty()) {
                std::string path = m_saveDialogState->resultPath;
                m_saveDialogState->resultPath.clear();

                lock.unlock();

                auto* targetEditor = m_saveAsTargetEditor;
                if (!targetEditor && m_activeEditor >= 0 && static_cast<size_t>(m_activeEditor) < m_editors.size()) {
                    targetEditor = m_editors[m_activeEditor].get();
                }

                if (!targetEditor || getEditorIndex(targetEditor) == -1) {
                    m_showSaveDialog = false;
                    m_isSaveAsCopy = false;
                    m_saveAsTargetEditor = nullptr;
                    return;
                }

                std::filesystem::path targetFilePath = ensureProjectExtension(pathFromUtf8(path));
                path = targetFilePath.string();

                std::error_code ec;
                auto targetPath = std::filesystem::weakly_canonical(targetFilePath, ec);

                // Check for collisions with other open or loading tabs
                bool hasDirtyCollision = false;
                bool hasLoadingCollision = false;
                int cleanCollidingIndex = -1;
                for (int i = 0; i < static_cast<int>(m_editors.size()); ++i) {
                    if (m_editors[i] && m_editors[i].get() != targetEditor && !m_editors[i]->getProjectFilePath().empty()) {
                        std::error_code edEc;
                        if (std::filesystem::weakly_canonical(m_editors[i]->getProjectFilePath(), edEc) == targetPath) {
                            if (m_editors[i]->isDirty()) {
                                hasDirtyCollision = true;
                            } else {
                                cleanCollidingIndex = i;
                            }
                            break;
                        }
                    }
                }
                for (const auto& pending : m_pendingLoads) {
                    if (!pending || pending->userCancelled || pending->projectPath.empty()) continue;
                    std::error_code pEc;
                    if (std::filesystem::weakly_canonical(pending->projectPath, pEc) == targetPath) {
                        hasLoadingCollision = true;
                        break;
                    }
                }

                if (hasDirtyCollision || hasLoadingCollision) {
                    NotificationManager::instance().addNotification(
                        "Cannot Overwrite Open File",
                        hasLoadingCollision
                            ? ("Cannot overwrite '" + path + "' because it is currently loading in another tab.")
                            : ("Cannot overwrite '" + path + "' because it is currently open with unsaved changes in another tab."),
                        NotificationType::Error);
                    m_showSaveDialog = false;
                    m_isSaveAsCopy = false;
                    m_saveAsTargetEditor = nullptr;
                    return;
                }

                if (m_isSaveAsCopy) {
                    saveEditorAs(targetEditor, targetFilePath, SaveAsMode::KeepCurrentFile);
                } else {
                    if (cleanCollidingIndex != -1) {
                        closeEditor(cleanCollidingIndex);
                    }
                    saveEditorAs(targetEditor, targetFilePath, SaveAsMode::SwitchToNewFile);
                }
                m_showSaveDialog = false;
                m_isSaveAsCopy = false;
                m_saveAsTargetEditor = nullptr;
                return;
            }

            // 2. Handle Error
            if (m_saveDialogState->hasError) {
                std::string msg = m_saveDialogState->errorMessage;
                m_saveDialogState->hasError = false;
                m_saveDialogState->errorMessage.clear();

                lock.unlock();
                NotificationManager::instance().addToast("Error", msg, NotificationType::Error);

                m_showSaveDialog = false;
                m_isSaveAsCopy = false;
                m_saveAsTargetEditor = nullptr;
                return;
            }

            // 3. Handle Cancel
            if (m_saveDialogState->isCancelled) {
                m_saveDialogState->isCancelled = false;
                m_showSaveDialog = false;
                m_isSaveAsCopy = false;
                m_saveAsTargetEditor = nullptr;
                return;
            }
        }
    }

    bool shouldStart = false;
    {
        std::lock_guard<std::mutex> lock(m_saveDialogState->mutex);
        if (!m_saveDialogState->isRunning && m_saveDialogState->resultPath.empty() && !m_saveDialogState->isCancelled && !m_saveDialogState->hasError) {
            shouldStart = true;
        }
    }

    if (shouldStart) {
        VLOG(2) << "Opening native file dialog for Save As.";
        {
            std::lock_guard<std::mutex> lock(m_saveDialogState->mutex);
            m_saveDialogState->isRunning = true;
            m_saveDialogState->isCancelled = false;
            m_saveDialogState->hasError = false;
        }

        auto state = m_saveDialogState;
        auto alive = m_appAlive;
        std::thread([state, alive]() {
            nfdu8char_t *outPath = nullptr;
            nfdsavedialogu8args_t args = {0};
            nfdu8filteritem_t filters[1] = { { "Factory Planner Project", "fpp" } };
            args.filterList = filters;
            args.filterCount = 1;

            nfdresult_t result = NFD_SaveDialogU8_With(&outPath, &args);

            if (alive && !alive->load()) {
                if (result == NFD_OKAY && outPath) {
                    NFD_FreePathU8(outPath);
                }
                std::lock_guard<std::mutex> threadLock(state->mutex);
                state->isRunning = false;
                return;
            }

            std::lock_guard<std::mutex> lock(state->mutex);
            if (result == NFD_OKAY && outPath) {
                state->resultPath = outPath;
                NFD_FreePathU8(outPath);
            } else if (result == NFD_CANCEL) {
                state->isCancelled = true;
            } else {
                state->hasError = true;
                state->errorMessage = "An error occurred while opening the save dialog.";
                LOG(ERROR) << "Save dialog error.";
            }

            state->isRunning = false;
        }).detach();
    }
}

void Application::requestCloseEditor(int index) {
    if (index < 0 || index >= static_cast<int>(m_editors.size())) return;

    auto* editor = m_editors[index].get();
    if (editor->isDirty()) {
        m_editorsToClose.clear();
        m_editorsToClose.push_back(editor);
        m_isQuitting = false;
        m_applyToAllEditors = false;
        m_showUnsavedChangesDialog = true;
        m_currentEditorToClose = editor;
    } else {
        closeEditor(index);
    }
}

void Application::requestQuit() {
    if (hasRunningDialog()) {
        NotificationManager::instance().addToast(
            "Dialog Open",
            "Please finish or cancel the active file dialog before quitting.",
            NotificationType::Warning);
        return;
    }

    m_editorsToClose.clear();
    for (const auto& editor : m_editors) {
        if (editor->isDirty()) {
            m_editorsToClose.push_back(editor.get());
        }
    }

    m_activeEditorIndexBeforeQuit = m_activeEditor;
    if (m_editorsToClose.empty()) {
        m_quitConfirmed = true; // No unsaved changes, safe to quit
        // Cancel all in-flight loading tabs (preserving their paths for saveSession on shutdown).
        bool signalledAny = false;
        for (auto& load : m_pendingLoads) {
            if (load && !load->userCancelled) {
                load->cancelledForShutdown = true;
                if (load->cancelFlag) {
                    load->cancelFlag->store(true, std::memory_order_relaxed);
                    signalledAny = true;
                }
            }
        }
        if (signalledAny) {
            GameDataCache::instance().notifyCancellation();
        }
        cancelMigrationAnalyze();
    } else {
        m_isQuitting = true;
        m_applyToAllEditors = false;
        m_showUnsavedChangesDialog = true;
        m_currentEditorToClose = m_editorsToClose.front();
    }
}

void Application::handleUnsavedChangesSave() {
    if (m_currentEditorToClose && m_currentEditorToClose->getProjectFilePath().empty()) {
        int idx = getEditorIndex(m_currentEditorToClose);
        if (idx != -1) {
            m_activeEditor = idx;
            m_focusRequested = idx;
        }
        m_isSaveAsCopy = false;
        m_saveAsTargetEditor = m_currentEditorToClose;
        m_showSaveDialog = true;
        m_showUnsavedChangesDialog = false;
        m_editorsToClose.clear();
        m_isQuitting = false;
        m_currentEditorToClose = nullptr;
    } else {
        bool saveSuccess = m_currentEditorToClose && m_currentEditorToClose->save();

        if (saveSuccess) {
            if (!m_isQuitting) {
                int idx = getEditorIndex(m_currentEditorToClose);
                if (idx != -1) closeEditor(idx);
            }
            if (m_applyToAllEditors) {
                std::vector<FactoryNodeEditor*> failedEditors;
                for (auto* otherEditor : m_editorsToClose) {
                    if (otherEditor == m_currentEditorToClose) continue;
                    if (!otherEditor->getProjectFilePath().empty() && otherEditor->save()) {
                        if (!m_isQuitting) {
                            int edIdx = getEditorIndex(otherEditor);
                            if (edIdx != -1) closeEditor(edIdx);
                        }
                    } else {
                        failedEditors.push_back(otherEditor);
                    }
                }
                if (!failedEditors.empty()) {
                    m_isQuitting = false;
                    m_applyToAllEditors = false;
                }
                m_editorsToClose = std::move(failedEditors);
            }

            processUnsavedChangesQueue();
        } else {
            m_isQuitting = false;
            m_applyToAllEditors = false;
        }
    }
}

void Application::processUnsavedChangesQueue() {
    if (!m_editorsToClose.empty() && m_editorsToClose.front() == m_currentEditorToClose) {
        m_editorsToClose.erase(m_editorsToClose.begin());
    }

    if (m_editorsToClose.empty()) {
        m_showUnsavedChangesDialog = false;
        m_currentEditorToClose = nullptr;

        if (m_isQuitting) {
            m_quitConfirmed = true;
            bool signalledAny = false;
            for (auto& load : m_pendingLoads) {
                if (load && !load->userCancelled) {
                    load->cancelledForShutdown = true;
                    if (load->cancelFlag) {
                        load->cancelFlag->store(true, std::memory_order_relaxed);
                        signalledAny = true;
                    }
                }
            }
            if (signalledAny) {
                GameDataCache::instance().notifyCancellation();
            }
            cancelMigrationAnalyze();
        }
    } else {
        // Move to next
        m_currentEditorToClose = m_editorsToClose.front();
        m_showUnsavedChangesDialog = true;
    }
}

int Application::getEditorIndex(FactoryNodeEditor *editor) const {
    for (size_t i = 0; i < m_editors.size(); ++i) {
        if (m_editors[i].get() == editor) return static_cast<int>(i);
    }
    return -1;
}

void Application::restoreSession() {
    m_restoringSession = true;
    SessionManager::instance().load();
    const auto& session = SessionManager::instance().getSessionState();
    m_showInspector = session.showInspector;
    m_showTotals = session.showTotals;
    m_showGlobals = session.showGlobals;
    m_showExplorer = session.showExplorer;
    m_showProblems = session.showProblems;
    m_showGenerator = session.showGenerator;
    m_packPanelOpen = session.packPanels;

    int restoredIndex = 0;
    for (const auto& path : session.openProjectPaths) {
        if (std::filesystem::exists(path)) {
            const bool isActiveRestored = (restoredIndex == session.activeProjectIndex);
            startProjectLoad("", path, path.stem().string(),
                             /*addToRecent=*/false,
                             /*fromSessionRestore=*/true,
                             /*focusOnReady=*/isActiveRestored);
            ++restoredIndex;
        } else {
            LOG(WARNING) << "Project file from previous session does not exist: " << path;
        }
    }
    if (!m_asyncLoadingEnabled &&
        session.activeProjectIndex >= 0 &&
        session.activeProjectIndex < static_cast<int>(m_editors.size())) {
        m_focusRequested = session.activeProjectIndex;
    }
    m_restoringSession = false;
}

void Application::reopenLastClosedEditor() {
    if (m_closedEditorHistory.empty()) return;

    std::filesystem::path lastClosedPath = m_closedEditorHistory.back();
    m_closedEditorHistory.pop_back();

    if (std::filesystem::exists(lastClosedPath)) {
        std::string projectName = lastClosedPath.stem().string();
        createNewEditor("", lastClosedPath, projectName);
        VLOG(1) << "Reopened last closed editor: " << lastClosedPath;
    } else {
        LOG(WARNING) << "Cannot reopen last closed editor, file does not exist: " << lastClosedPath;
        NotificationManager::instance().addToast("Reopen Failed",
            "The last closed project file does not exist: " + lastClosedPath.string(),
            NotificationType::Warning);
    }
}

void Application::saveSession() {
    if (m_restoringSession) return; // Don't save while restoring

    struct SessionTabEntry {
        uint64_t orderSeq = 0;
        std::filesystem::path path;
        bool isActive = false;
    };

    const int activeEditorIdx = m_isQuitting ? m_activeEditorIndexBeforeQuit : m_activeEditor;
    std::vector<SessionTabEntry> entries;
    entries.reserve(m_editors.size() + m_pendingLoads.size());

    bool hasActiveEditor = false;
    for (size_t i = 0; i < m_editors.size(); ++i) {
        if (!m_editors[i]) continue;
        uint64_t seq = 0;
        if (auto it = m_editorTabOrder.find(m_editors[i].get()); it != m_editorTabOrder.end()) {
            seq = it->second;
        } else {
            seq = m_nextTabOrderSeq++;
            m_editorTabOrder[m_editors[i].get()] = seq;
        }
        const bool active = (static_cast<int>(i) == activeEditorIdx);
        if (active) hasActiveEditor = true;
        entries.push_back(SessionTabEntry{seq, m_editors[i]->getProjectFilePath(), active});
    }

    for (const auto& load : m_pendingLoads) {
        if (!load || load->userCancelled) continue;
        const bool active = !hasActiveEditor &&
                            ((m_lastFocusedPendingLoadId != 0 && load->id == m_lastFocusedPendingLoadId) ||
                             (m_lastFocusedPendingLoadId == 0 && load->focusOnReady));
        entries.push_back(SessionTabEntry{load->tabOrderSeq, load->projectPath, active});
    }

    std::stable_sort(entries.begin(), entries.end(),
                     [](const SessionTabEntry& a, const SessionTabEntry& b) {
                         return a.orderSeq < b.orderSeq;
                     });

    SessionState state;
    state.openProjectPaths.reserve(entries.size());
    state.activeProjectIndex = -1;
    for (size_t i = 0; i < entries.size(); ++i) {
        state.openProjectPaths.push_back(entries[i].path);
        if (entries[i].isActive && state.activeProjectIndex == -1) {
            state.activeProjectIndex = static_cast<int>(i);
        }
    }
    state.showInspector = m_showInspector;
    state.showTotals = m_showTotals;
    state.showGlobals = m_showGlobals;
    state.showExplorer = m_showExplorer;
    state.showProblems = m_showProblems;
    state.showGenerator = m_showGenerator;
    state.packPanels = m_packPanelOpen;
    SessionManager::instance().setSessionState(state);
    SessionManager::instance().save();
}

bool Application::isCanonicalPathOpenOrLoading(const std::filesystem::path& path,
                                               uint64_t* matchingPendingLoadIdOut) const {
    if (matchingPendingLoadIdOut) {
        *matchingPendingLoadIdOut = 0;
    }
    if (path.empty()) return false;

    std::error_code ec;
    auto targetPath = std::filesystem::weakly_canonical(path, ec);
    if (ec || targetPath.empty()) {
        targetPath = path.lexically_normal();
    }

    for (const auto& editor : m_editors) {
        if (!editor || editor->getProjectFilePath().empty()) continue;
        std::error_code edEc;
        auto edPath = std::filesystem::weakly_canonical(editor->getProjectFilePath(), edEc);
        if (edEc || edPath.empty()) {
            edPath = editor->getProjectFilePath().lexically_normal();
        }
        if (edPath == targetPath) {
            return true;
        }
    }

    for (const auto& load : m_pendingLoads) {
        if (!load || load->userCancelled || load->cancelledForShutdown || load->projectPath.empty()) continue;
        std::error_code pEc;
        auto pPath = std::filesystem::weakly_canonical(load->projectPath, pEc);
        if (pEc || pPath.empty()) {
            pPath = load->projectPath.lexically_normal();
        }
        if (pPath == targetPath) {
            if (matchingPendingLoadIdOut) {
                *matchingPendingLoadIdOut = load->id;
            }
            return true;
        }
    }

    return false;
}

bool Application::validateNewEditor(const std::string &name, const std::filesystem::path &location) {
    (void)name;
    if (location.empty() || (!location.parent_path().empty() && !std::filesystem::exists(location.parent_path()))) {
        LOG(ERROR) << "Invalid location: " << location;
        NotificationManager::instance().addToast("Invalid Project Location",
            "The specified project location is invalid or does not exist.",
            NotificationType::Error);
        return false;
    }

    uint64_t matchingPendingId = 0;
    if (isCanonicalPathOpenOrLoading(location, &matchingPendingId)) {
        VLOG(1) << "Editor for file '" << location << "' already exists or is currently loading.";
        if (matchingPendingId != 0) {
            m_focusPendingLoadId = matchingPendingId;
        }
        m_showFileAlreadyOpenPopup = true;
        return false;
    }

    return true;
}

std::shared_ptr<const GameData> Application::loadGameDataForNewEditor(const std::filesystem::path &path) {
    if (path.empty()) {
        VLOG(1) << "Game data path is empty.";
        return FactoryGraph::defaultEmptyGameData(); // Empty GameData -> load GameData from save file
    }

    VLOG(1) << "Game data path: " << path;
    GameDataManager initDataManager;
    std::string errorMessage;

    if (!initDataManager.loadFromFile(path, errorMessage)) {
        LOG(ERROR) << "Failed to load game data from file: " << errorMessage;
        NotificationManager::instance().addNotification("Error Loading Game Data",
            "Failed to load game data: " + (errorMessage.empty() ? "Unknown error" : errorMessage),
            NotificationType::Error);
        return nullptr;
    }

    LOG(INFO) << "Game data loaded successfully.";
    return initDataManager.currentShared();
}

void Application::createNewEditor(const std::filesystem::path &gameDataFilePath, const std::filesystem::path &location,
                                  const std::string &name, bool addToRecent) {
    startProjectLoad(gameDataFilePath, location, name, addToRecent,
                     /*fromSessionRestore=*/false,
                     /*focusOnReady=*/true,
                     /*preloadedPack=*/nullptr);
}

void Application::startProjectLoad(const std::filesystem::path& gameDataFilePath,
                                   const std::filesystem::path& location,
                                   const std::string& name,
                                   bool addToRecent,
                                   bool fromSessionRestore,
                                   bool focusOnReady,
                                   std::shared_ptr<const LoadedPack> preloadedPack) {
    if (!validateNewEditor(name, location)) {
        return;
    }

    if (!m_asyncLoadingEnabled) {
        auto gameData = loadGameDataForNewEditor(gameDataFilePath);
        if (!gameData) {
            return;
        }

        LOG(INFO) << "Creating new editor '" << name << "'";

        auto newEditor = std::make_unique<FactoryNodeEditor>(std::move(gameData), location, name);
        if (!newEditor->isLoadedSuccessfully()) {
            return;
        }

        if (!std::filesystem::exists(location) && location.has_filename()) {
            newEditor->save();
            VLOG(1) << "Initialized new project file on disk: " << location;
        }

        const uint64_t tabOrder = m_nextTabOrderSeq++;
        m_editorTabOrder[newEditor.get()] = tabOrder;
        m_editors.push_back(std::move(newEditor));

        applyThemeToAllEditors();
        setActiveEditor(static_cast<int>(m_editors.size()) - 1);
        m_focusRequested = m_activeEditor;
        saveSession();

        if (addToRecent) {
            RecentFiles::instance().addFile(location);
        }
        return;
    }

    std::error_code existsEc;
    const bool fileExists = std::filesystem::exists(location, existsEc) && !existsEc;
    const bool isNewProject = !fileExists;

    auto load = std::make_unique<PendingProjectLoad>();
    load->id = m_nextPendingLoadId++;
    load->tabOrderSeq = m_nextTabOrderSeq++;
    load->projectPath = location;
    load->displayName = name;
    load->windowId = computeEditorWindowId(location, name, load->id);
    load->isNewProject = isNewProject;
    load->addToRecent = addToRecent;
    load->fromSessionRestore = fromSessionRestore;
    load->focusOnReady = focusOnReady;
    load->cancelFlag = std::make_shared<std::atomic<bool>>(false);
    load->shared = std::make_shared<PendingLoadSharedState>();
    load->shared->stage = isNewProject ? "Loading game data..." : "Reading project...";
    load->shared->fraction = -1.0f;

    const uint64_t loadId = load->id;
    const std::string notifTitle = (isNewProject ? "Creating " : "Loading ") + name;
    const std::string notifTag = "project_load:" + load->windowId;
    auto cancelFlag = load->cancelFlag;
    auto alive = m_appAlive;
    load->notificationId = NotificationManager::instance().beginProgress(
        notifTitle,
        load->shared->stage,
        notifTag,
        [this, alive, loadId, cancelFlag]() {
            if (cancelFlag) {
                cancelFlag->store(true, std::memory_order_relaxed);
            }
            GameDataCache::instance().notifyCancellation();
            if (alive && alive->load(std::memory_order_relaxed)) {
                this->cancelPendingLoad(loadId);
            }
        });

    const uint64_t notificationId = load->notificationId;
    const std::filesystem::path gameDataRoot = SettingsManager::instance().getSettings().gameDataPath;
    auto shared = load->shared;

    load->worker = std::thread(
        [gameDataFilePath, location, name, isNewProject, addToRecent, gameDataRoot,
         notificationId, cancelFlag, shared, preloadedPack = std::move(preloadedPack)]() mutable {
            auto isCancelled = [&]() -> bool {
                return cancelFlag && cancelFlag->load(std::memory_order_relaxed);
            };
            auto reportProgress = [&](float frac, const std::string& stage) {
                {
                    std::lock_guard<std::mutex> lock(shared->mutex);
                    shared->fraction = frac;
                    shared->stage = stage;
                }
                if (notificationId != 0 && !isCancelled()) {
                    NotificationManager::instance().updateProgress(notificationId, frac, stage);
                } else {
                    NotificationManager::instance().triggerWakeup();
                }
            };
            auto finishCancelled = [&]() {
                {
                    std::lock_guard<std::mutex> lock(shared->mutex);
                    shared->cancelled = true;
                    shared->done = true;
                }
                shared->cv.notify_all();
                NotificationManager::instance().triggerWakeup();
            };
            auto finishError = [&](std::string err) {
                {
                    std::lock_guard<std::mutex> lock(shared->mutex);
                    shared->error = std::move(err);
                    shared->done = true;
                }
                shared->cv.notify_all();
                NotificationManager::instance().triggerWakeup();
            };
            auto finishSuccess = [&](std::unique_ptr<PreparedProject> prep) {
                {
                    std::lock_guard<std::mutex> lock(shared->mutex);
                    shared->prepared = std::move(prep);
                    shared->fraction = 1.0f;
                    shared->stage = "Ready";
                    shared->done = true;
                }
                shared->cv.notify_all();
                NotificationManager::instance().triggerWakeup();
            };

            try {
                if (isCancelled()) {
                    finishCancelled();
                    return;
                }

                if (!isNewProject) {
                    // Stage 1 (0.00 -> 0.05): Read & validate project header + resolve pack manifest
                    reportProgress(0.02f, "Reading project...");
                    ProjectLoadHeader header;
                    std::string headerErr;
                    if (!ProjectIO::readAndValidateProjectHeader(location, header, headerErr)) {
                        finishError(headerErr.empty() ? "Failed to read project file." : headerErr);
                        return;
                    }
                    if (isCancelled()) {
                        finishCancelled();
                        return;
                    }

                    std::filesystem::path manifestPath = gameDataFilePath;
                    if (manifestPath.empty()) {
                        manifestPath = ProjectIO::resolvePackageManifestForProject(
                            header.game_id, header.data_version, gameDataRoot);
                    }

                    std::shared_ptr<const LoadedPack> acquiredPack;
                    if (manifestPath.empty()) {
                        if (header.game_id.empty()) {
                            // Empty-game project created without a game pack (e.g. minimal fixture)
                            auto emptyPack = std::make_shared<LoadedPack>();
                            emptyPack->game_data = FactoryGraph::defaultEmptyGameData();
                            emptyPack->recipe_search_index = std::make_shared<const gamedata::RecipeSearchIndex>(
                                gamedata::RecipeSearchIndex::build(*emptyPack->game_data));
                            acquiredPack = std::move(emptyPack);
                        } else {
                            finishError("Game data package not found for project: " + pathToUtf8(location) +
                                        " (game.id: " + header.game_id + ")");
                            return;
                        }
                    } else {
                        // Stage 2 (0.05 -> 0.85): Acquire shared LoadedPack from GameDataCache
                        std::string packLabel = header.game_id;
                        if (!header.data_version.empty()) {
                            if (!packLabel.empty()) packLabel += " ";
                            packLabel += header.data_version;
                        }
                        if (packLabel.empty()) {
                            packLabel = manifestPath.parent_path().filename().string();
                        }
                        if (packLabel.empty()) {
                            packLabel = "game data";
                        }

                        reportProgress(0.05f, "Loading " + packLabel + "...");
                        PackAcquireResult acq = GameDataCache::instance().acquire(
                            manifestPath,
                            cancelFlag.get(),
                            [&](const gamedata::LoadProgress& lp) {
                                const float mapped = (lp.fraction >= 0.0f)
                                    ? (0.05f + 0.80f * std::clamp(lp.fraction, 0.0f, 1.0f))
                                    : -1.0f;
                                std::string stageMsg = lp.stage.empty()
                                    ? ("Loading " + packLabel + "...")
                                    : ("Loading " + packLabel + " — " + lp.stage);
                                reportProgress(mapped, stageMsg);
                            });
                        if (acq.cancelled || isCancelled()) {
                            finishCancelled();
                            return;
                        }
                        if (!acq.ok || !acq.pack) {
                            finishError(acq.error.empty() ? "Failed to load game data package." : acq.error);
                            return;
                        }
                        acquiredPack = std::move(acq.pack);
                    }

                    if (isCancelled()) {
                        finishCancelled();
                        return;
                    }

                    // Stage 3 (0.85 -> 0.92): Deserialize FactoryGraph off-thread
                    reportProgress(0.85f, "Deserializing factory graph...");
                    ProjectLoadResult loadRes;
                    if (!ProjectIO::deserializeProjectFromHeader(header, std::move(acquiredPack), loadRes)) {
                        finishError(loadRes.error.empty() ? "Failed to deserialize project." : loadRes.error);
                        return;
                    }
                    if (isCancelled()) {
                        finishCancelled();
                        return;
                    }

                    // Stage 4 (0.92 -> 1.00): Initial LP solve off-thread
                    reportProgress(0.92f, "Solving factory...");
                    auto solver = std::make_unique<FactorySolver>();
                    const FactorySolver::SolverResult solveRes = solver->solve(*loadRes.graph);
                    if (isCancelled()) {
                        finishCancelled();
                        return;
                    }

                    auto prep = std::make_unique<PreparedProject>();
                    prep->project_file_path = location;
                    prep->title = name;
                    prep->is_new_project = false;
                    prep->add_to_recent = addToRecent;
                    prep->pack = std::move(loadRes.pack);
                    prep->graph = std::move(loadRes.graph);
                    prep->solver = std::move(solver);
                    prep->initial_solve_result = solveRes;
                    prep->root_camera = loadRes.root_camera;
                    prep->load_warnings = std::move(loadRes.warnings);
                    finishSuccess(std::move(prep));
                } else {
                    // Brand-new project
                    std::shared_ptr<const LoadedPack> acquiredPack;
                    if (gameDataFilePath.empty()) {
                        auto emptyPack = std::make_shared<LoadedPack>();
                        emptyPack->game_data = FactoryGraph::defaultEmptyGameData();
                        emptyPack->recipe_search_index = std::make_shared<const gamedata::RecipeSearchIndex>(
                            gamedata::RecipeSearchIndex::build(*emptyPack->game_data));
                        acquiredPack = std::move(emptyPack);
                    } else {
                        std::string packLabel = gameDataFilePath.parent_path().filename().string();
                        if (packLabel.empty()) packLabel = "game data";
                        reportProgress(0.05f, "Loading " + packLabel + "...");
                        PackAcquireResult acq = GameDataCache::instance().acquire(
                            gameDataFilePath,
                            cancelFlag.get(),
                            [&](const gamedata::LoadProgress& lp) {
                                const float mapped = (lp.fraction >= 0.0f)
                                    ? (0.05f + 0.85f * std::clamp(lp.fraction, 0.0f, 1.0f))
                                    : -1.0f;
                                std::string stageMsg = lp.stage.empty()
                                    ? ("Loading " + packLabel + "...")
                                    : ("Loading " + packLabel + " — " + lp.stage);
                                reportProgress(mapped, stageMsg);
                            });
                        if (acq.cancelled || isCancelled()) {
                            finishCancelled();
                            return;
                        }
                        if (!acq.ok || !acq.pack) {
                            finishError(acq.error.empty() ? "Failed to load game data package." : acq.error);
                            return;
                        }
                        acquiredPack = std::move(acq.pack);
                    }

                    if (isCancelled()) {
                        finishCancelled();
                        return;
                    }

                    reportProgress(0.92f, "Initializing project...");
                    auto graph = std::make_unique<FactoryGraph>(acquiredPack->game_data);
                    auto solver = std::make_unique<FactorySolver>();
                    const FactorySolver::SolverResult solveRes = solver->solve(*graph);
                    if (isCancelled()) {
                        finishCancelled();
                        return;
                    }

                    auto prep = std::make_unique<PreparedProject>();
                    prep->project_file_path = location;
                    prep->title = name;
                    prep->is_new_project = true;
                    prep->add_to_recent = addToRecent;
                    prep->pack = std::move(acquiredPack);
                    prep->graph = std::move(graph);
                    prep->solver = std::move(solver);
                    prep->initial_solve_result = solveRes;
                    prep->root_camera = SubgraphCamera{Vec2{0.0f, 0.0f}, 1.0f, /*initialized=*/true};
                    finishSuccess(std::move(prep));
                }
            } catch (const std::exception& e) {
                finishError(std::string("Exception loading project: ") + e.what());
            } catch (...) {
                finishError("Unknown exception loading project.");
            }
        });

    if (focusOnReady) {
        m_focusPendingLoadId = load->id;
    }
    m_pendingLoads.push_back(std::move(load));
    saveSession();
}

std::vector<uint64_t> Application::getPendingLoadIds() const {
    std::vector<uint64_t> ids;
    ids.reserve(m_pendingLoads.size());
    for (const auto& load : m_pendingLoads) {
        if (load && !load->userCancelled && !load->cancelledForShutdown) {
            ids.push_back(load->id);
        }
    }
    return ids;
}

bool Application::cancelPendingLoad(uint64_t loadId) {
    auto it = std::find_if(m_pendingLoads.begin(), m_pendingLoads.end(),
                           [loadId](const std::unique_ptr<PendingProjectLoad>& l) {
                               return l && l->id == loadId;
                           });
    if (it == m_pendingLoads.end()) {
        return false;
    }

    auto load = std::move(*it);
    m_pendingLoads.erase(it);

    load->userCancelled = true;
    if (load->cancelFlag) {
        load->cancelFlag->store(true, std::memory_order_relaxed);
    }
    GameDataCache::instance().notifyCancellation();

    if (load->notificationId != 0) {
        NotificationManager::instance().dismiss(load->notificationId);
        load->notificationId = 0;
    }
    if (m_focusPendingLoadId == loadId) {
        m_focusPendingLoadId = 0;
    }
    if (m_lastFocusedPendingLoadId == loadId) {
        m_lastFocusedPendingLoadId = 0;
    }

    m_cancellingLoads.push_back(std::move(load));
    saveSession();
    return true;
}

void Application::cancelAllPendingLoads() {
    bool changed = false;
    for (auto& load : m_pendingLoads) {
        if (!load) continue;
        load->userCancelled = true;
        if (load->cancelFlag) {
            load->cancelFlag->store(true, std::memory_order_relaxed);
        }
        if (load->notificationId != 0) {
            NotificationManager::instance().dismiss(load->notificationId);
            load->notificationId = 0;
        }
        m_cancellingLoads.push_back(std::move(load));
        changed = true;
    }
    m_pendingLoads.clear();
    m_focusPendingLoadId = 0;
    m_lastFocusedPendingLoadId = 0;
    if (changed) {
        GameDataCache::instance().notifyCancellation();
        saveSession();
    }
}

void Application::cancelMigrationAnalyze() {
    if (!m_migrateAnalyzeJob) return;

    auto job = std::move(m_migrateAnalyzeJob);
    if (job->cancelFlag) {
        job->cancelFlag->store(true, std::memory_order_relaxed);
    }
    GameDataCache::instance().notifyCancellation();
    if (job->notificationId != 0) {
        NotificationManager::instance().dismiss(job->notificationId);
        job->notificationId = 0;
    }
    m_cancellingMigrateJobs.push_back(std::move(job));
}

void Application::shutdownAllAsyncWorkers() {
    bool signalledAny = false;
    for (auto& load : m_pendingLoads) {
        if (!load) continue;
        if (load->cancelFlag) {
            load->cancelFlag->store(true, std::memory_order_relaxed);
            signalledAny = true;
        }
        if (load->notificationId != 0) {
            NotificationManager::instance().dismiss(load->notificationId);
            load->notificationId = 0;
        }
    }
    for (auto& load : m_cancellingLoads) {
        if (load && load->cancelFlag) {
            load->cancelFlag->store(true, std::memory_order_relaxed);
            signalledAny = true;
        }
    }
    if (m_migrateAnalyzeJob) {
        if (m_migrateAnalyzeJob->cancelFlag) {
            m_migrateAnalyzeJob->cancelFlag->store(true, std::memory_order_relaxed);
            signalledAny = true;
        }
        if (m_migrateAnalyzeJob->notificationId != 0) {
            NotificationManager::instance().dismiss(m_migrateAnalyzeJob->notificationId);
            m_migrateAnalyzeJob->notificationId = 0;
        }
    }
    for (auto& job : m_cancellingMigrateJobs) {
        if (job && job->cancelFlag) {
            job->cancelFlag->store(true, std::memory_order_relaxed);
            signalledAny = true;
        }
    }

    if (signalledAny) {
        GameDataCache::instance().notifyCancellation();
    }

    for (auto& load : m_pendingLoads) {
        if (load && load->worker.joinable()) {
            load->worker.join();
        }
    }
    m_pendingLoads.clear();

    for (auto& load : m_cancellingLoads) {
        if (load && load->worker.joinable()) {
            load->worker.join();
        }
    }
    m_cancellingLoads.clear();

    if (m_migrateAnalyzeJob) {
        if (m_migrateAnalyzeJob->worker.joinable()) {
            m_migrateAnalyzeJob->worker.join();
        }
        m_migrateAnalyzeJob.reset();
    }

    for (auto& job : m_cancellingMigrateJobs) {
        if (job && job->worker.joinable()) {
            job->worker.join();
        }
    }
    m_cancellingMigrateJobs.clear();
}

void Application::pumpAsyncTasks() {
    // 1. Reap finished cancelled project loads without blocking.
    for (auto it = m_cancellingLoads.begin(); it != m_cancellingLoads.end();) {
        bool isDone = true;
        if (*it && (*it)->shared) {
            std::lock_guard<std::mutex> lock((*it)->shared->mutex);
            isDone = (*it)->shared->done;
        }
        if (isDone) {
            if (*it && (*it)->worker.joinable()) {
                (*it)->worker.join();
            }
            it = m_cancellingLoads.erase(it);
        } else {
            ++it;
        }
    }

    // 2. Reap finished active project loads and hand them off in-place to FactoryNodeEditor.
    bool sessionChanged = false;
    for (size_t i = 0; i < m_pendingLoads.size();) {
        auto& loadPtr = m_pendingLoads[i];
        if (!loadPtr || !loadPtr->shared) {
            m_pendingLoads.erase(m_pendingLoads.begin() + static_cast<std::ptrdiff_t>(i));
            continue;
        }
        if (loadPtr->cancelledForShutdown) {
            // Keep entry in m_pendingLoads until ~Application() saves session & joins it.
            ++i;
            continue;
        }

        bool isDone = false;
        {
            std::lock_guard<std::mutex> lock(loadPtr->shared->mutex);
            isDone = loadPtr->shared->done;
        }
        if (!isDone) {
            ++i;
            continue;
        }

        auto load = std::move(loadPtr);
        m_pendingLoads.erase(m_pendingLoads.begin() + static_cast<std::ptrdiff_t>(i));

        if (load->worker.joinable()) {
            load->worker.join();
        }

        bool cancelled = load->userCancelled;
        std::string error;
        std::unique_ptr<PreparedProject> prepared;
        {
            std::lock_guard<std::mutex> lock(load->shared->mutex);
            cancelled = cancelled || load->shared->cancelled;
            error = std::move(load->shared->error);
            prepared = std::move(load->shared->prepared);
        }

        if (m_focusPendingLoadId == load->id) {
            m_focusPendingLoadId = 0;
        }

        if (cancelled) {
            if (load->notificationId != 0) {
                NotificationManager::instance().dismiss(load->notificationId);
            }
            if (m_lastFocusedPendingLoadId == load->id) {
                m_lastFocusedPendingLoadId = 0;
            }
            sessionChanged = true;
            continue;
        }

        if (!error.empty() || !prepared) {
            const std::string errMsg = error.empty() ? "Failed to load project." : error;
            LOG(ERROR) << "Async project load failed for '" << load->projectPath << "': " << errMsg;
            if (load->notificationId != 0) {
                NotificationManager::instance().completeProgress(
                    load->notificationId,
                    "Error Loading Project",
                    errMsg,
                    NotificationType::Error,
                    NotificationManager::defaultDurationSeconds(NotificationType::Error));
            } else {
                NotificationManager::instance().addNotification(
                    "Error Loading Project", errMsg, NotificationType::Error);
            }
            if (m_lastFocusedPendingLoadId == load->id) {
                m_lastFocusedPendingLoadId = 0;
            }
            sessionChanged = true;
            continue;
        }

        const bool isNewProject = prepared->is_new_project;
        const bool addToRecent = prepared->add_to_recent;
        const std::filesystem::path projPath = prepared->project_file_path;

        auto newEditor = std::make_unique<FactoryNodeEditor>(std::move(*prepared));
        if (!newEditor->isLoadedSuccessfully()) {
            if (load->notificationId != 0) {
                NotificationManager::instance().completeProgress(
                    load->notificationId,
                    "Error Loading Project",
                    "Failed to initialize editor for " + load->displayName + ".",
                    NotificationType::Error,
                    NotificationManager::defaultDurationSeconds(NotificationType::Error));
            }
            sessionChanged = true;
            continue;
        }

        if (isNewProject && !std::filesystem::exists(projPath) && projPath.has_filename()) {
            newEditor->save();
            VLOG(1) << "Initialized new project file on disk: " << projPath;
        }

        // Insert into m_editors preserving original tabOrderSeq order.
        size_t insertIdx = m_editors.size();
        for (size_t j = 0; j < m_editors.size(); ++j) {
            auto seqIt = m_editorTabOrder.find(m_editors[j].get());
            const uint64_t existingSeq = (seqIt != m_editorTabOrder.end()) ? seqIt->second : 0;
            if (load->tabOrderSeq < existingSeq) {
                insertIdx = j;
                break;
            }
        }

        FactoryNodeEditor* editorRaw = newEditor.get();
        m_editorTabOrder[editorRaw] = load->tabOrderSeq;
        m_editors.insert(m_editors.begin() + static_cast<std::ptrdiff_t>(insertIdx), std::move(newEditor));

        const int insertedInt = static_cast<int>(insertIdx);
        if (m_activeEditor >= insertedInt) {
            ++m_activeEditor;
        }
        if (m_focusRequested >= insertedInt) {
            ++m_focusRequested;
        }

        applyThemeToEditor(editorRaw);

        const bool shouldFocus = load->focusOnReady && !m_showUnsavedChangesDialog;
        if (shouldFocus) {
            setActiveEditor(insertedInt);
            m_focusRequested = insertedInt;
        } else if (m_activeEditor == -1) {
            setActiveEditor(insertedInt);
        }
        if (m_lastFocusedPendingLoadId == load->id) {
            m_lastFocusedPendingLoadId = 0;
        }

        if (load->notificationId != 0) {
            NotificationManager::instance().completeProgress(
                load->notificationId,
                "Project Loaded",
                load->displayName + " is ready.",
                NotificationType::Success,
                2.5f,
                /*recordInHistory=*/false);
        }

        if (addToRecent && !projPath.empty()) {
            RecentFiles::instance().addFile(projPath);
        }
        sessionChanged = true;
    }

    if (sessionChanged) {
        saveSession();
    }

    // 3. Reap finished cancelled migration jobs without blocking.
    for (auto it = m_cancellingMigrateJobs.begin(); it != m_cancellingMigrateJobs.end();) {
        bool isDone = true;
        if (*it && (*it)->shared) {
            std::lock_guard<std::mutex> lock((*it)->shared->mutex);
            isDone = (*it)->shared->done;
        }
        if (isDone) {
            if (*it && (*it)->worker.joinable()) {
                (*it)->worker.join();
            }
            it = m_cancellingMigrateJobs.erase(it);
        } else {
            ++it;
        }
    }

    // 4. Reap active migration analysis job when complete.
    if (m_migrateAnalyzeJob && m_migrateAnalyzeJob->shared) {
        bool isDone = false;
        {
            std::lock_guard<std::mutex> lock(m_migrateAnalyzeJob->shared->mutex);
            isDone = m_migrateAnalyzeJob->shared->done;
        }
        if (isDone) {
            auto job = std::move(m_migrateAnalyzeJob);
            if (job->worker.joinable()) {
                job->worker.join();
            }

            bool cancelled = false;
            std::string error;
            std::shared_ptr<const LoadedPack> targetPack;
            std::optional<MigrationResult> result;
            {
                std::lock_guard<std::mutex> lock(job->shared->mutex);
                cancelled = job->shared->cancelled;
                error = std::move(job->shared->error);
                targetPack = std::move(job->shared->targetPack);
                result = std::move(job->shared->result);
            }

            if (job->notificationId != 0) {
                if (cancelled) {
                    NotificationManager::instance().dismiss(job->notificationId);
                } else if (!error.empty() || !result.has_value() || !result->ok) {
                    const std::string errMsg = !error.empty()
                        ? error
                        : (result.has_value() && !result->error.empty()
                               ? result->error
                               : "Migration analysis failed.");
                    NotificationManager::instance().completeProgress(
                        job->notificationId,
                        "Migration Analysis Failed",
                        errMsg,
                        NotificationType::Error,
                        NotificationManager::defaultDurationSeconds(NotificationType::Error),
                        /*recordInHistory=*/false);
                } else {
                    NotificationManager::instance().completeProgress(
                        job->notificationId,
                        "Migration Preview Ready",
                        "Review migration impact in the dialog.",
                        NotificationType::Success,
                        2.5f,
                        /*recordInHistory=*/false);
                }
            }

            if (!cancelled && m_showMigratePackModal && m_migrateModal.targetEditor == job->targetEditor) {
                if (!error.empty()) {
                    m_migrateModal.loadError = error;
                } else if (result.has_value() && result->ok) {
                    m_migrateModal.loadError.clear();
                    m_migrateModal.analyzedManifestPath = job->targetManifestPath;
                    m_migrateModal.analyzedRemapPorts = job->remapReorderedPorts;
                    m_migrateModal.analyzedAllowOtherGameId = job->allowDifferentGameId;
                    m_migrateModal.analyzedTargetPack = std::move(targetPack);
                    m_migrateModal.previewResult = std::move(*result);
                } else {
                    m_migrateModal.loadError = (result.has_value() && !result->error.empty())
                        ? result->error
                        : "Failed to analyze target pack.";
                }
            }
        }
    }

    // 5. Pump per-editor Production Generator async jobs so completed jobs reap promptly.
    for (auto& editor : m_editors) {
        if (editor) {
            editor->pumpGeneratorAsync();
        }
    }
}

void Application::waitForPendingLoads() {
    while (true) {
        std::shared_ptr<PendingLoadSharedState> nextShared;
        for (const auto& load : m_pendingLoads) {
            if (load && !load->cancelledForShutdown && load->shared) {
                nextShared = load->shared;
                break;
            }
        }
        if (!nextShared) {
            for (const auto& load : m_cancellingLoads) {
                if (load && load->shared) {
                    nextShared = load->shared;
                    break;
                }
            }
        }
        if (!nextShared) {
            break;
        }
        {
            std::unique_lock<std::mutex> lock(nextShared->mutex);
            nextShared->cv.wait(lock, [&]() { return nextShared->done; });
        }
        pumpAsyncTasks();
    }
    pumpAsyncTasks();
}

void Application::waitForMigrationAnalyze() {
    while (true) {
        std::shared_ptr<MigrateAnalyzeSharedState> nextShared;
        if (m_migrateAnalyzeJob && m_migrateAnalyzeJob->shared) {
            nextShared = m_migrateAnalyzeJob->shared;
        } else if (!m_cancellingMigrateJobs.empty() && m_cancellingMigrateJobs.front() &&
                   m_cancellingMigrateJobs.front()->shared) {
            nextShared = m_cancellingMigrateJobs.front()->shared;
        }
        if (!nextShared) {
            break;
        }
        {
            std::unique_lock<std::mutex> lock(nextShared->mutex);
            nextShared->cv.wait(lock, [&]() { return nextShared->done; });
        }
        pumpAsyncTasks();
    }
    pumpAsyncTasks();
}

void Application::drawPendingLoadTab(PendingProjectLoad& load,
                                     unsigned int projectDockId,
                                     bool dockingEnabled,
                                     std::vector<uint64_t>& loadsToCancel) {
    if (dockingEnabled) {
        ImGuiCond dockCond = m_dockResetThisFrame ? ImGuiCond_Always : ImGuiCond_FirstUseEver;
        ImGui::SetNextWindowDockID(projectDockId, dockCond);
    }

    if (m_focusPendingLoadId == load.id &&
        !m_showUnsavedChangesDialog &&
        !m_showFileAlreadyOpenPopup &&
        !ImGui::IsPopupOpen("Unsaved Changes", ImGuiPopupFlags_AnyPopupId)) {
        ImGui::SetNextWindowFocus();
    }

    const std::string tabLabel = disambiguateTabTitle(load.displayName, load.projectPath, &load);
    const std::string windowTitle = tabLabel + " (Loading...)###" + load.windowId;

    ImGui::PushStyleVar(ImGuiStyleVar_WindowMinSize, ImVec2(320, 240));
    bool isOpen = true;
    ImGuiWindowFlags flags =
        ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse;
    if (load.fromSessionRestore && !load.focusOnReady) {
        flags |= ImGuiWindowFlags_NoFocusOnAppearing;
    }
    const bool visible = ImGui::Begin(windowTitle.c_str(), &isOpen, flags);
    ImGui::PopStyleVar();

    if (ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows)) {
        m_lastFocusedPendingLoadId = load.id;
    }

    if (visible) {
        std::string stageText;
        float progress = -1.0f;
        if (load.shared) {
            std::lock_guard<std::mutex> lock(load.shared->mutex);
            stageText = load.shared->stage;
            progress = load.shared->fraction;
        }

        const theme::ThemePalette& pal = theme::getActiveThemePalette();
        const ImVec2 avail = ImGui::GetContentRegionAvail();
        const float cardW = std::clamp(avail.x - 48.0f * m_dpiScale, 200.0f * m_dpiScale, 420.0f * m_dpiScale);
        const float spinnerR = 16.0f * m_dpiScale;
        const float barH = std::max(5.0f, std::round(6.0f * m_dpiScale));
        const float estCardH = spinnerR * 2.0f + ImGui::GetTextLineHeightWithSpacing() * 4.5f +
                               barH + ImGui::GetFrameHeight() + 36.0f * m_dpiScale;
        const float startX = std::max(0.0f, (avail.x - cardW) * 0.5f);
        const float startY = std::max(0.0f, (avail.y - estCardH) * 0.45f);

        ImGui::SetCursorPos(ImVec2(startX, startY));
        ImGui::BeginGroup();
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + cardW);

        // Centered animated spinner
        const float spinSlotH = spinnerR * 2.0f + 8.0f * m_dpiScale;
        const ImVec2 spinOrigin = ImGui::GetCursorScreenPos();
        ImGui::Dummy(ImVec2(cardW, spinSlotH));
        if (ImDrawList* dl = ImGui::GetWindowDrawList()) {
            const float angle = static_cast<float>(std::fmod(ImGui::GetTime() * 4.5, 6.283185307179586));
            ui_icons::drawSpinner(
                dl,
                ImVec2(spinOrigin.x + cardW * 0.5f, spinOrigin.y + spinSlotH * 0.5f),
                spinnerR,
                ImGui::GetColorU32(pal.accent),
                angle,
                std::max(2.0f, 2.5f * m_dpiScale));
        }

        ImGui::Spacing();

        // Centered project title
        const ImVec2 titleSz = ImGui::CalcTextSize(tabLabel.c_str());
        if (titleSz.x < cardW) {
            ImGui::SetCursorPosX(startX + (cardW - titleSz.x) * 0.5f);
        }
        ImGui::TextColored(pal.textPrimary, "%s", tabLabel.c_str());

        // Muted file path
        if (!load.projectPath.empty()) {
            const std::string pathStr = pathToUtf8(load.projectPath);
            const ImVec2 pathSz = ImGui::CalcTextSize(pathStr.c_str());
            if (pathSz.x < cardW) {
                ImGui::SetCursorPosX(startX + (cardW - pathSz.x) * 0.5f);
            }
            ImGui::TextColored(pal.textMuted, "%s", pathStr.c_str());
        }

        ImGui::Spacing();

        // Stage text + optional percentage
        std::string stageLine = stageText.empty() ? "Loading..." : stageText;
        if (progress >= 0.0f) {
            char pctBuf[16];
            std::snprintf(pctBuf, sizeof(pctBuf), " (%.0f%%)", std::round(std::clamp(progress, 0.0f, 1.0f) * 100.0f));
            stageLine += pctBuf;
        }
        const ImVec2 stageSz = ImGui::CalcTextSize(stageLine.c_str());
        if (stageSz.x < cardW) {
            ImGui::SetCursorPosX(startX + (cardW - stageSz.x) * 0.5f);
        }
        ImGui::TextColored(pal.textMuted, "%s", stageLine.c_str());

        ImGui::Spacing();

        // Themed progress bar
        const ImVec2 barPos = ImGui::GetCursorScreenPos();
        ImGui::Dummy(ImVec2(cardW, barH));
        drawThemedProgressBar(ImGui::GetWindowDrawList(), barPos, cardW, barH, progress, ImGui::GetTime(), pal);

        ImGui::Spacing();
        ImGui::Spacing();

        // Centered Cancel button
        const float cancelBtnW = 104.0f * m_dpiScale;
        ImGui::SetCursorPosX(startX + std::max(0.0f, (cardW - cancelBtnW) * 0.5f));
        if (ImGui::Button("Cancel", ImVec2(cancelBtnW, 0.0f))) {
            loadsToCancel.push_back(load.id);
        }

        ImGui::PopTextWrapPos();
        ImGui::EndGroup();
    }

    ImGui::End();

    if (!isOpen) {
        if (std::find(loadsToCancel.begin(), loadsToCancel.end(), load.id) == loadsToCancel.end()) {
            loadsToCancel.push_back(load.id);
        }
    }
}

bool Application::saveActiveEditor() {
    if (m_activeEditor < 0 || static_cast<size_t>(m_activeEditor) >= m_editors.size()) {
        return false; // No active editor to save
    }

    auto &editor = m_editors[m_activeEditor];
    if (editor) {
        if (editor->getProjectFilePath().empty()) {
            m_isSaveAsCopy = false;
            m_saveAsTargetEditor = editor.get();
            m_showSaveDialog = true;
            return false;
        }
        if (editor->save()) {
            RecentFiles::instance().addFile(editor->getProjectFilePath());
            return true;
        }
    }
    return false;
}

bool Application::saveEditorAs(FactoryNodeEditor* editor, const std::filesystem::path &newFilePath, SaveAsMode mode) {
    if (!editor) {
        return false;
    }
    std::filesystem::path resolvedPath = ensureProjectExtension(newFilePath);
    bool success = editor->saveAs(resolvedPath, mode);
    if (success && !editor->getProjectFilePath().empty()) {
        RecentFiles::instance().addFile(editor->getProjectFilePath());
    }
    return success;
}

bool Application::saveActiveEditorAs(const std::filesystem::path &newFilePath, SaveAsMode mode) {
    if (m_activeEditor < 0 || static_cast<size_t>(m_activeEditor) >= m_editors.size()) {
        return false; // No active editor to save
    }
    return saveEditorAs(m_editors[m_activeEditor].get(), newFilePath, mode);
}

void Application::saveAll() {
    for (auto& editor : m_editors) {
        if (editor) {
            editor->save();
        }
    }
}

void Application::copyActiveEditor() {
    if (m_activeEditor < 0 || static_cast<size_t>(m_activeEditor) >= m_editors.size()) {
        return; // No active editor to copy
    }
    auto &editor = m_editors[m_activeEditor];
    if (editor) {
        ed::SetCurrentEditor(editor->getContext());
        editor->copy(m_copyBuffer);
        ed::SetCurrentEditor(nullptr);
    }
}

void Application::cutActiveEditor() {
    if (m_activeEditor < 0 || static_cast<size_t>(m_activeEditor) >= m_editors.size()) {
        return; // No active editor to cut
    }
    auto &editor = m_editors[m_activeEditor];
    if (editor) {
        ed::SetCurrentEditor(editor->getContext());
        editor->cut(m_copyBuffer);
        ed::SetCurrentEditor(nullptr);
    }
}

void Application::pasteActiveEditor(bool mapExternalConnections) {
    if (m_activeEditor < 0 || static_cast<size_t>(m_activeEditor) >= m_editors.size()) {
        return; // No active editor to paste into
    }
    auto &editor = m_editors[m_activeEditor];
    if (editor) {
        ed::SetCurrentEditor(editor->getContext());
        editor->paste(m_copyBuffer, mapExternalConnections);
        ed::SetCurrentEditor(nullptr);
    }
}

void Application::duplicateActiveEditor() {
    if (FactoryNodeEditor* editor = getActiveEditor()) {
        editor->duplicateSelection();
    }
}

void Application::undoActiveEditor() {
    if (m_activeEditor < 0 || static_cast<size_t>(m_activeEditor) >= m_editors.size()) {
        return; // No active editor to undo
    }
    auto &editor = m_editors[m_activeEditor];
    if (editor) {
        ed::SetCurrentEditor(editor->getContext());
        editor->undo();
        ed::SetCurrentEditor(nullptr);
    }
}

void Application::redoActiveEditor() {
    if (m_activeEditor < 0 || static_cast<size_t>(m_activeEditor) >= m_editors.size()) {
        return; // No active editor to redo
    }
    auto &editor = m_editors[m_activeEditor];
    if (editor) {
        ed::SetCurrentEditor(editor->getContext());
        editor->redo();
        ed::SetCurrentEditor(nullptr);
    }
}

void Application::selectAllActiveEditor() {
    if (m_activeEditor < 0 || static_cast<size_t>(m_activeEditor) >= m_editors.size()) {
        return; // No active editor to select all
    }
    auto &editor = m_editors[m_activeEditor];
    if (editor) {
        ed::SetCurrentEditor(editor->getContext());
        editor->selectAll();
        ed::SetCurrentEditor(nullptr);
    }
}

void Application::toggleMuteActiveEditor() {
    if (m_activeEditor < 0 || static_cast<size_t>(m_activeEditor) >= m_editors.size()) {
        return;
    }
    auto &editor = m_editors[m_activeEditor];
    if (editor) {
        ed::SetCurrentEditor(editor->getContext());
        editor->toggleMuteSelectedNodes();
        ed::SetCurrentEditor(nullptr);
    }
}

void Application::groupSelectedActiveEditor() {
    if (m_activeEditor < 0 || static_cast<size_t>(m_activeEditor) >= m_editors.size()) {
        return;
    }
    auto &editor = m_editors[m_activeEditor];
    if (editor) {
        ed::SetCurrentEditor(editor->getContext());
        editor->groupSelectedIntoSubgraph();
        ed::SetCurrentEditor(nullptr);
    }
}

void Application::autoArrangeActiveEditor(bool wholeCanvasOnly) {
    if (m_activeEditor < 0 || static_cast<size_t>(m_activeEditor) >= m_editors.size()) {
        return;
    }
    auto &editor = m_editors[m_activeEditor];
    if (editor) {
        ed::SetCurrentEditor(editor->getContext());
        editor->autoArrange(wholeCanvasOnly);
        ed::SetCurrentEditor(nullptr);
    }
}

void Application::ungroupSelectedActiveEditor() {
    if (m_activeEditor < 0 || static_cast<size_t>(m_activeEditor) >= m_editors.size()) {
        return;
    }
    auto &editor = m_editors[m_activeEditor];
    if (editor) {
        ed::SetCurrentEditor(editor->getContext());
        editor->ungroupSelectedSubgraphs();
        ed::SetCurrentEditor(nullptr);
    }
}

void Application::createNewSubgraphActiveEditor() {
    if (m_activeEditor < 0 || static_cast<size_t>(m_activeEditor) >= m_editors.size()) {
        return;
    }
    auto &editor = m_editors[m_activeEditor];
    if (editor) {
        ed::SetCurrentEditor(editor->getContext());
        editor->createEmptySubgraphAtViewportCenter();
        ed::SetCurrentEditor(nullptr);
    }
}

void Application::stepInActiveEditor(bool allowHovered, bool allowSelected) {
    if (m_activeEditor < 0 || static_cast<size_t>(m_activeEditor) >= m_editors.size()) {
        return;
    }
    auto &editor = m_editors[m_activeEditor];
    if (editor) {
        ed::SetCurrentEditor(editor->getContext());
        editor->stepInHoveredOrSelected(allowHovered, allowSelected);
        ed::SetCurrentEditor(nullptr);
    }
}

void Application::stepOutActiveEditor() {
    if (m_activeEditor < 0 || static_cast<size_t>(m_activeEditor) >= m_editors.size()) {
        return;
    }
    auto &editor = m_editors[m_activeEditor];
    if (editor) {
        ed::SetCurrentEditor(editor->getContext());
        editor->stepOutToParent();
        ed::SetCurrentEditor(nullptr);
    }
}

void Application::navigateBackActiveEditor() {
    if (m_activeEditor < 0 || static_cast<size_t>(m_activeEditor) >= m_editors.size()) {
        return;
    }
    auto &editor = m_editors[m_activeEditor];
    if (editor) {
        ed::SetCurrentEditor(editor->getContext());
        editor->navigateBack();
        ed::SetCurrentEditor(nullptr);
    }
}

void Application::navigateForwardActiveEditor() {
    if (m_activeEditor < 0 || static_cast<size_t>(m_activeEditor) >= m_editors.size()) {
        return;
    }
    auto &editor = m_editors[m_activeEditor];
    if (editor) {
        ed::SetCurrentEditor(editor->getContext());
        editor->navigateForward();
        ed::SetCurrentEditor(nullptr);
    }
}

void Application::showFlowActiveEditor() {
    if (m_activeEditor < 0 || static_cast<size_t>(m_activeEditor) >= m_editors.size()) {
        return; // No active editor to show flow
    }
    auto &editor = m_editors[m_activeEditor];
    if (editor) {
        ed::SetCurrentEditor(editor->getContext());
        editor->showFlow();
        ed::SetCurrentEditor(nullptr);
    }
}

void Application::fitViewActiveEditor() {
    if (m_activeEditor < 0 || static_cast<size_t>(m_activeEditor) >= m_editors.size()) {
        return;
    }
    auto &editor = m_editors[m_activeEditor];
    if (editor) {
        ed::SetCurrentEditor(editor->getContext());
        editor->fitView();
        ed::SetCurrentEditor(nullptr);
    }
}

void Application::fitSelectionActiveEditor() {
    if (FactoryNodeEditor* editor = getActiveEditor()) {
        editor->fitSelection();
    }
}

void Application::resetZoomActiveEditor() {
    if (FactoryNodeEditor* editor = getActiveEditor()) {
        editor->resetZoom();
    }
}


void Application::closeEditor(int index) {
    // index is signed; compare safely with size()
    if (index < 0 || static_cast<size_t>(index) >= m_editors.size()) return;

    if (m_editors[index].get() == m_saveAsTargetEditor) {
        m_saveAsTargetEditor = nullptr;
    }
    if (m_editors[index].get() == m_migrateModal.targetEditor) {
        cancelMigrationAnalyze();
        m_migrateModal = MigratePackModalState{};
        m_showMigratePackModal = false;
        m_openMigratePackPopupNextFrame = false;
    }

    auto &editor = m_editors[index];
    std::string closedPkgId;
    if (editor) {
        m_editorTabOrder.erase(editor.get());
        closedPkgId = editor->getIconPackageId();
        std::filesystem::path projectPath = editor->getProjectFilePath();
        if (!projectPath.empty() && std::filesystem::exists(projectPath)) {
            m_closedEditorHistory.push_back(projectPath);
        }
    }

    m_editors.erase(m_editors.begin() + index);

    if (!closedPkgId.empty()) {
        const bool stillInUse = std::any_of(m_editors.begin(), m_editors.end(), [&](const auto& ed) {
            return ed && ed->getIconPackageId() == closedPkgId;
        });
        if (!stillInUse) {
            IconCache::instance().invalidate(closedPkgId);
        }
    }

    // Adjust activeEditor:
    if (m_editors.empty()) {
        m_activeEditor = -1;
        m_focusRequested = -1;
    } else {
        if (index < m_activeEditor) {
            --m_activeEditor;
        } else if (m_activeEditor >= static_cast<int>(m_editors.size())) {
            m_activeEditor = static_cast<int>(m_editors.size()) - 1;
        }
        m_focusRequested = m_activeEditor;
    }

    saveSession();
}



std::string Application::disambiguateTabTitle(const std::string& name,
                                              const std::filesystem::path& path,
                                              const void* selfIdentity) const {
    std::string displayName = name;

    int count = 0;
    std::vector<std::filesystem::path> collidingPaths;
    for (const auto& ed : m_editors) {
        if (ed && ed->getName() == name) {
            ++count;
            if (static_cast<const void*>(ed.get()) != selfIdentity && !ed->getProjectFilePath().empty()) {
                collidingPaths.push_back(ed->getProjectFilePath());
            }
        }
    }
    for (const auto& load : m_pendingLoads) {
        if (!load || load->userCancelled || load->cancelledForShutdown) continue;
        if (load->displayName == name) {
            ++count;
            if (static_cast<const void*>(load.get()) != selfIdentity && !load->projectPath.empty()) {
                collidingPaths.push_back(load->projectPath);
            }
        }
    }

    if (count > 1 && !path.empty()) {
        std::string suffix = getDisambiguatedPathSuffix(path, collidingPaths);
        if (!suffix.empty()) {
            displayName += " (" + suffix + ")";
        }
    }

    return displayName;
}

std::string Application::getTabTitle(size_t index) const {
    if (index >= m_editors.size() || !m_editors[index]) return "";

    const auto& editor = m_editors[index];
    return disambiguateTabTitle(editor->getName(), editor->getProjectFilePath(), editor.get());
}

void Application::handleCloseEditors(const std::vector<int>& editorsToClose) {
    if (editorsToClose.empty()) return;

    std::vector<FactoryNodeEditor*> dirtyEditors;
    for (int idx : editorsToClose) {
        if (idx >= 0 && idx < static_cast<int>(m_editors.size()) && m_editors[idx]) {
            if (m_editors[idx]->isDirty()) {
                dirtyEditors.push_back(m_editors[idx].get());
            }
        }
    }

    // Sort descending to safely close clean tabs by index
    std::vector<int> sortedIndices = editorsToClose;
    std::sort(sortedIndices.rbegin(), sortedIndices.rend());
    for (int idx : sortedIndices) {
        if (idx >= 0 && idx < static_cast<int>(m_editors.size()) && m_editors[idx]) {
            if (!m_editors[idx]->isDirty()) {
                closeEditor(idx);
            }
        }
    }

    if (!dirtyEditors.empty()) {
        m_editorsToClose = std::move(dirtyEditors);
        m_isQuitting = false;
        m_applyToAllEditors = false;
        m_showUnsavedChangesDialog = true;
        m_currentEditorToClose = m_editorsToClose.front();
        // Do not request window focus here: focusing a background window closes open modal popups!
    }
}

void Application::resetWindowLayout() {
    m_resetLayoutRequested = true;
    m_dockLayoutInitialized = false;
    m_showInspector = true;
    m_showTotals = true;
    m_showGlobals = true;
    m_showExplorer = false;
    m_showProblems = false;
    m_showGenerator = false;
    if (FactoryNodeEditor* activeEd = getActiveEditor(); activeEd && activeEd->getGraph()) {
        const auto& gd = activeEd->getGraph()->getGameData();
        for (const auto& panel : gd.panels) {
            m_packPanelOpen[formatPackPanelKey(gd.game.id, panel.id)] = panel.default_open;
        }
    }
    ImGui::ClearIniSettings();
    const std::filesystem::path iniPath = getExecutableDirectory().value_or(std::filesystem::current_path()) / "docking_layout.ini";
    std::error_code ec;
    std::filesystem::remove(iniPath, ec);
}

void Application::closeEditorByName(const std::string& name) {
    if (name.empty()) return;
    std::error_code ec;
    auto targetCanonical = std::filesystem::weakly_canonical(name, ec);
    auto it = std::find_if(m_editors.begin(), m_editors.end(), [&](const auto& editor) {
        if (!editor) return false;
        if (!ec && !targetCanonical.empty() && !editor->getProjectFilePath().empty()) {
            std::error_code edEc;
            if (std::filesystem::weakly_canonical(editor->getProjectFilePath(), edEc) == targetCanonical) {
                return true;
            }
        }
        return editor->getName() == name;
    });
    if (it != m_editors.end()) {
        int index = static_cast<int>(std::distance(m_editors.begin(), it));
        requestCloseEditor(index);
    }
}

void Application::closeActiveEditor() {
    if (m_editors.empty()) return;

    if (m_activeEditor >= 0 && static_cast<size_t>(m_activeEditor) < m_editors.size()) {
        requestCloseEditor(m_activeEditor);
    } else {
        // No focused editor, close the last tab as a sensible default
        requestCloseEditor(static_cast<int>(m_editors.size()) - 1);
    }
}


std::string Application::generateDefaultEditorName() {
    std::set<int> usedNumbers;
    const std::string prefix = "Factory_";

    auto extractNumber = [&](const std::string& name) {
        if (name.length() > prefix.length() && name.substr(0, prefix.length()) == prefix) {
            std::string numberPart = name.substr(prefix.length());

            // Check if the rest is a valid number
            if (!numberPart.empty() && std::all_of(numberPart.begin(), numberPart.end(), ::isdigit)) {
                try {
                    int number = std::stoi(numberPart);
                    usedNumbers.insert(number);
                } catch (...) {
                    // Ignore parsing errors (e.g. out of range)
                }
            }
        }
    };

    for (const auto &editor: m_editors) {
        if (editor) {
            extractNumber(editor->getName());
        }
    }
    for (const auto& load : m_pendingLoads) {
        if (load && !load->userCancelled) {
            extractNumber(load->displayName);
        }
    }

    try {
        const auto& defaultPath = SettingsManager::instance().getSettings().defaultProjectPath;
        if (std::filesystem::exists(defaultPath) && std::filesystem::is_directory(defaultPath)) {
            for (const auto& entry : std::filesystem::directory_iterator(defaultPath)) {
                if (entry.is_regular_file() && entry.path().extension() == ".fpp") {
                    extractNumber(entry.path().stem().string());
                }
            }
        }
    } catch (const std::exception& e) {
        LOG(ERROR) << "Failed to scan default project directory for naming: " << e.what();
    }

    int nextNumber = 1;
    while (usedNumbers.count(nextNumber) > 0) {
        nextNumber++;
    }

    return prefix + std::to_string(nextNumber);
}

bool Application::hasActiveAnimations() const {
    if (!m_pendingLoads.empty() || m_migrateAnalyzeJob != nullptr) {
        return true;
    }
    if (IconCache::instance().busy()) {
        return true;
    }
    if (NotificationManager::instance().hasActiveNotifications()) {
        return true;
    }
    for (const auto& editor : m_editors) {
        if (editor && editor->hasActiveAnimations()) {
            return true;
        }
    }
    return false;
}

bool Application::hasRunningDialog() const {
    if (m_dirDialogState) {
        std::lock_guard<std::mutex> lock(m_dirDialogState->mutex);
        if (m_dirDialogState->isRunning) return true;
    }
    if (m_openDialogState) {
        std::lock_guard<std::mutex> lock(m_openDialogState->mutex);
        if (m_openDialogState->isRunning) return true;
    }
    if (m_saveDialogState) {
        std::lock_guard<std::mutex> lock(m_saveDialogState->mutex);
        if (m_saveDialogState->isRunning) return true;
    }
    if (m_migrateCopyDialogState) {
        std::lock_guard<std::mutex> lock(m_migrateCopyDialogState->mutex);
        if (m_migrateCopyDialogState->isRunning) return true;
    }
    return false;
}

void Application::openMigratePackModal() {
    FactoryNodeEditor* activeEd = getActiveEditor();
    if (!activeEd || !activeEd->getGraph()) return;

    activeEd->commitPendingEdits();
    cancelMigrationAnalyze();
    syncIconCacheWithSettings(/*forceRescan=*/true, /*invalidatePackCache=*/false);

    m_migrateModal = MigratePackModalState{};
    m_migrateModal.targetEditor = activeEd;
    std::error_code ec;
    m_migrateModal.createBackupBeforeSave =
        !activeEd->getProjectFilePath().empty() &&
        std::filesystem::exists(activeEd->getProjectFilePath(), ec) && !ec;
    m_migrateModal.remapReorderedPorts = true;
    m_migrateModal.showOtherGames = false;

    m_showMigratePackModal = true;
    m_openMigratePackPopupNextFrame = true;
}

void Application::startMigrationAnalyze(FactoryNodeEditor* editor,
                                        const std::filesystem::path& targetManifestPath,
                                        bool remapReorderedPorts,
                                        bool allowDifferentGameId) {
    if (!editor || !editor->getGraph()) return;

    cancelMigrationAnalyze();
    m_migrateModal.clearPreview();

    if (!m_asyncLoadingEnabled) {
        PackAcquireResult acq = GameDataCache::instance().acquire(targetManifestPath);
        if (!acq.ok || !acq.pack || !acq.pack->game_data) {
            m_migrateModal.loadError = acq.error.empty()
                ? ("Failed to load target pack: " + targetManifestPath.string())
                : acq.error;
            return;
        }
        MigrationOptions opts;
        opts.allow_different_game_id = allowDifferentGameId;
        opts.remap_reordered_ports = remapReorderedPorts;
        MigrationResult res = ProjectMigrator::migrate(*editor->getGraph(), acq.pack->game_data, opts);
        if (!res.ok) {
            m_migrateModal.loadError = res.error;
        } else {
            m_migrateModal.analyzedManifestPath = targetManifestPath;
            m_migrateModal.analyzedRemapPorts = remapReorderedPorts;
            m_migrateModal.analyzedAllowOtherGameId = allowDifferentGameId;
            m_migrateModal.analyzedTargetPack = std::move(acq.pack);
            m_migrateModal.previewResult = std::move(res);
        }
        return;
    }

    // Snapshot graph on the UI thread (< 1 ms) so the worker is fully isolated from live UI state.
    nlohmann::json graphSnapshotJson = editor->getGraph()->serialize();
    std::shared_ptr<const GameData> sourceGameData = editor->getGraph()->getGameDataShared();

    auto job = std::make_unique<MigrateAnalyzeJob>();
    job->id = m_nextMigrateJobId++;
    job->targetEditor = editor;
    job->targetManifestPath = targetManifestPath;
    job->remapReorderedPorts = remapReorderedPorts;
    job->allowDifferentGameId = allowDifferentGameId;
    job->cancelFlag = std::make_shared<std::atomic<bool>>(false);
    job->shared = std::make_shared<MigrateAnalyzeSharedState>();
    job->shared->stage = "Loading target pack...";
    job->shared->fraction = 0.0f;

    auto cancelFlag = job->cancelFlag;
    auto alive = m_appAlive;
    job->notificationId = NotificationManager::instance().beginProgress(
        "Analyzing Migration",
        "Loading target pack...",
        "migrate_analyze",
        [this, alive, cancelFlag]() {
            if (cancelFlag) {
                cancelFlag->store(true, std::memory_order_relaxed);
            }
            GameDataCache::instance().notifyCancellation();
            if (alive && alive->load(std::memory_order_relaxed)) {
                this->cancelMigrationAnalyze();
            }
        });

    const uint64_t notificationId = job->notificationId;
    auto shared = job->shared;
    job->worker = std::thread(
        [targetManifestPath, remapReorderedPorts, allowDifferentGameId,
         graphSnapshotJson = std::move(graphSnapshotJson),
         sourceGameData = std::move(sourceGameData),
         notificationId, cancelFlag, shared]() mutable {
            auto isCancelled = [&]() -> bool {
                return cancelFlag && cancelFlag->load(std::memory_order_relaxed);
            };
            auto reportProgress = [&](float frac, const std::string& stage) {
                {
                    std::lock_guard<std::mutex> lock(shared->mutex);
                    shared->fraction = frac;
                    shared->stage = stage;
                }
                if (notificationId != 0 && !isCancelled()) {
                    NotificationManager::instance().updateProgress(notificationId, frac, stage);
                } else {
                    NotificationManager::instance().triggerWakeup();
                }
            };
            auto finishCancelled = [&]() {
                {
                    std::lock_guard<std::mutex> lock(shared->mutex);
                    shared->cancelled = true;
                    shared->done = true;
                }
                shared->cv.notify_all();
                NotificationManager::instance().triggerWakeup();
            };
            auto finishError = [&](std::string err) {
                {
                    std::lock_guard<std::mutex> lock(shared->mutex);
                    shared->error = std::move(err);
                    shared->done = true;
                }
                shared->cv.notify_all();
                NotificationManager::instance().triggerWakeup();
            };

            try {
                if (isCancelled()) {
                    finishCancelled();
                    return;
                }

                std::string packLabel = targetManifestPath.parent_path().filename().string();
                if (packLabel.empty()) packLabel = "target pack";

                // Stage 1 (0.00 -> 0.80): Acquire target pack via GameDataCache
                reportProgress(0.02f, "Loading " + packLabel + "...");
                PackAcquireResult acq = GameDataCache::instance().acquire(
                    targetManifestPath,
                    cancelFlag.get(),
                    [&](const gamedata::LoadProgress& lp) {
                        const float mapped = (lp.fraction >= 0.0f)
                            ? (0.80f * std::clamp(lp.fraction, 0.0f, 1.0f))
                            : -1.0f;
                        const std::string stageMsg = lp.stage.empty()
                            ? ("Loading " + packLabel + "...")
                            : ("Loading " + packLabel + " — " + lp.stage);
                        reportProgress(mapped, stageMsg);
                    });

                if (acq.cancelled || isCancelled()) {
                    finishCancelled();
                    return;
                }
                if (!acq.ok || !acq.pack || !acq.pack->game_data) {
                    finishError(acq.error.empty()
                        ? ("Failed to load target pack: " + targetManifestPath.string())
                        : acq.error);
                    return;
                }

                // Stage 2 (0.80 -> 0.90): Reconstruct isolated snapshot graph
                reportProgress(0.82f, "Preparing graph snapshot...");
                auto snapshotGraph = std::make_unique<FactoryGraph>(sourceGameData);
                if (!snapshotGraph->deserialize(graphSnapshotJson, sourceGameData)) {
                    const std::string err = snapshotGraph->getLastLoadError();
                    finishError(err.empty() ? "Failed to prepare graph snapshot for migration." : err);
                    return;
                }
                if (isCancelled()) {
                    finishCancelled();
                    return;
                }

                // Stage 3 (0.90 -> 1.00): Run ProjectMigrator::migrate()
                reportProgress(0.90f, "Computing migration diff...");
                MigrationOptions opts;
                opts.allow_different_game_id = allowDifferentGameId;
                opts.remap_reordered_ports = remapReorderedPorts;
                MigrationResult res = ProjectMigrator::migrate(*snapshotGraph, acq.pack->game_data, opts);
                if (isCancelled()) {
                    finishCancelled();
                    return;
                }

                {
                    std::lock_guard<std::mutex> lock(shared->mutex);
                    shared->fraction = 1.0f;
                    shared->stage = "Ready";
                    shared->targetPack = std::move(acq.pack);
                    shared->result = std::move(res);
                    shared->done = true;
                }
                shared->cv.notify_all();
                NotificationManager::instance().triggerWakeup();
            } catch (const std::exception& e) {
                finishError(std::string("Exception analyzing migration: ") + e.what());
            } catch (...) {
                finishError("Unknown exception analyzing migration.");
            }
        });

    m_migrateAnalyzeJob = std::move(job);
}

bool Application::migrateEditorInPlace(FactoryNodeEditor* editor, MigrationResult&& result,
                                       bool createBackupBeforeFirstSave,
                                       std::shared_ptr<const LoadedPack> targetPack) {
    if (!editor || !editor->getGraph() || !result.ok || !result.migrated_graph) {
        return false;
    }

    const std::string oldIconPkgId = editor->getIconPackageId();
    const MigrationReport report = result.report; // Keep a copy before moving result

    if (!editor->applyMigration(std::move(result), createBackupBeforeFirstSave, std::move(targetPack))) {
        return false;
    }

    // Invalidate old icon package if no remaining tab uses it
    const std::string newIconPkgId = editor->getIconPackageId();
    if (!oldIconPkgId.empty() && oldIconPkgId != newIconPkgId) {
        const bool stillInUse = std::any_of(m_editors.begin(), m_editors.end(), [&](const auto& ed) {
            return ed && ed->getIconPackageId() == oldIconPkgId;
        });
        if (!stillInUse) {
            IconCache::instance().invalidate(oldIconPkgId);
        }
    }

    // Reconcile pack-defined panels for the new game data package
    const auto& newGd = editor->getGraph()->getGameData();
    for (const auto& panel : newGd.panels) {
        const std::string key = newGd.game.id + ":" + panel.id;
        m_packPanelOpen.try_emplace(key, panel.default_open);
    }

    if (report.hasErrors() || !report.problems.empty()) {
        m_showProblems = true;
        m_focusProblemsPanelNextFrame = true;
    }

    const std::string tgtLabel = report.target_data_version.empty()
        ? report.target_game_name
        : (report.target_game_name + " " + report.target_data_version);

    if (report.hasErrors()) {
        NotificationManager::instance().addNotification(
            "Migrated with Issues",
            "Switched to " + tgtLabel + " (" +
                std::to_string(report.newly_unresolved_nodes) + " newly unresolved node(s), " +
                std::to_string(report.broken_wires.size()) + " broken/inactive wire(s)). "
                "Autosave is paused until you save.",
            NotificationType::Warning,
            6.0f);
    } else if (report.hasWarnings()) {
        NotificationManager::instance().addNotification(
            "Migration Complete (Warnings)",
            "Switched to " + tgtLabel + " (" +
                std::to_string(report.remapped_ports.size()) + " remapped port(s), " +
                std::to_string(report.machine_fallbacks.size()) + " machine fallback(s)). "
                "Autosave is paused until you save.",
            NotificationType::Warning,
            5.0f);
    } else {
        NotificationManager::instance().addToast(
            "Migration Complete",
            "Switched cleanly to " + tgtLabel + ". Autosave is paused until you save.",
            NotificationType::Info,
            4.5f);
    }

    return true;
}

void Application::pollMigrateCopySaveDialog() {
    if (!m_migrateModal.waitingForCopyDialog || !m_migrateCopyDialogState) return;

    std::string chosenPath;
    std::string errMsg;
    bool cancelled = false;
    {
        std::lock_guard<std::mutex> lock(m_migrateCopyDialogState->mutex);
        if (m_migrateCopyDialogState->isRunning) return;
        if (!m_migrateCopyDialogState->resultPath.empty()) {
            chosenPath = m_migrateCopyDialogState->resultPath;
            m_migrateCopyDialogState->resultPath.clear();
        } else if (m_migrateCopyDialogState->hasError) {
            errMsg = m_migrateCopyDialogState->errorMessage;
            m_migrateCopyDialogState->hasError = false;
            m_migrateCopyDialogState->errorMessage.clear();
        } else if (m_migrateCopyDialogState->isCancelled) {
            cancelled = true;
            m_migrateCopyDialogState->isCancelled = false;
        } else {
            return;
        }
    }

    m_migrateModal.waitingForCopyDialog = false;

    if (!errMsg.empty()) {
        NotificationManager::instance().addToast("Error", errMsg, NotificationType::Error);
        return;
    }
    if (cancelled || chosenPath.empty()) {
        return;
    }

    if (!m_migrateModal.previewResult.has_value() || !m_migrateModal.previewResult->ok ||
        !m_migrateModal.previewResult->migrated_graph) {
        NotificationManager::instance().addToast(
            "Migration Failed", "Preview result is no longer available.", NotificationType::Error);
        return;
    }

    const std::filesystem::path resolvedPath = ensureProjectExtension(std::filesystem::path(chosenPath));
    if (isCanonicalPathOpenOrLoading(resolvedPath)) {
        NotificationManager::instance().addNotification(
            "Cannot Overwrite Open File",
            "Cannot save migrated copy to '" + resolvedPath.string() +
                "' because that project is currently open or loading in a tab.",
            NotificationType::Error);
        return;
    }

    const SubgraphCamera* rootCam = nullptr;
    SubgraphCamera copiedRootCam;
    if (m_migrateModal.targetEditor && m_migrateModal.targetEditor->getRootCamera().initialized) {
        copiedRootCam = m_migrateModal.targetEditor->getRootCamera();
        rootCam = &copiedRootCam;
    }

    const FactoryGraph& migratedGraph = *m_migrateModal.previewResult->migrated_graph;
    if (!ProjectIO::saveProject(resolvedPath, migratedGraph, nullptr, rootCam)) {
        return;
    }

    const std::filesystem::path targetManifest = m_migrateModal.pendingCopyTargetManifest;
    const MigrationReport reportCopy = m_migrateModal.previewResult->report;
    std::shared_ptr<const LoadedPack> keepAlivePack = m_migrateModal.analyzedTargetPack;
    cancelMigrationAnalyze();
    m_migrateModal = MigratePackModalState{};
    m_showMigratePackModal = false;

    startProjectLoad(targetManifest, resolvedPath, resolvedPath.stem().string(),
                     /*addToRecent=*/true,
                     /*fromSessionRestore=*/false,
                     /*focusOnReady=*/true,
                     std::move(keepAlivePack));
    if (reportCopy.hasErrors() || !reportCopy.problems.empty()) {
        m_showProblems = true;
        m_focusProblemsPanelNextFrame = true;
    }
}

void Application::drawMigratePackModal() {
    if (!m_showMigratePackModal) return;

    FactoryNodeEditor* editor = m_migrateModal.targetEditor;
    if (!editor || !editor->getGraph() || getEditorIndex(editor) == -1) {
        cancelMigrationAnalyze();
        m_migrateModal = MigratePackModalState{};
        m_showMigratePackModal = false;
        m_openMigratePackPopupNextFrame = false;
        return;
    }

    if (m_openMigratePackPopupNextFrame) {
        ImGui::OpenPopup("Migrate / Switch Game Data");
        m_openMigratePackPopupNextFrame = false;
    }

    ImVec2 center = ImGui::GetMainViewport()->GetCenter();
    ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(700.0f * m_dpiScale, 580.0f * m_dpiScale), ImGuiCond_Appearing);
    ImGui::SetNextWindowSizeConstraints(ImVec2(520.0f * m_dpiScale, 420.0f * m_dpiScale),
                                        ImVec2(FLT_MAX, FLT_MAX));

    bool modalOpen = true;
    if (!ImGui::BeginPopupModal("Migrate / Switch Game Data", &modalOpen)) {
        if (!modalOpen) {
            cancelMigrationAnalyze();
            m_migrateModal = MigratePackModalState{};
            m_showMigratePackModal = false;
        }
        return;
    }

    const bool isAnalyzing = (m_migrateAnalyzeJob != nullptr);

    const theme::ThemePalette& pal = theme::getActiveThemePalette();
    const GameData& curGd = editor->getGraph()->getGameData();
    const std::string curGameId = curGd.game.id;
    const std::string curGameName = curGd.game.name.empty() ? curGameId : curGd.game.name;
    const std::string curVer = curGd.game.data_version;

    std::error_code curCanonEc;
    const std::filesystem::path curManifestCanon = curGd.manifest_path.empty()
        ? std::filesystem::path{}
        : std::filesystem::weakly_canonical(curGd.manifest_path, curCanonEc);

    auto resolvePkgManifest = [&](const GameDataPackage& pkg) {
        std::error_code ec;
        if (pkg.dataFilePath.is_absolute() || (std::filesystem::exists(pkg.dataFilePath, ec) && !ec)) {
            return pkg.dataFilePath;
        }
        return SettingsManager::instance().getSettings().gameDataPath / pkg.dataFilePath;
    };

    auto isCurrentPackage = [&](const GameDataPackage& pkg) {
        const std::filesystem::path p = resolvePkgManifest(pkg);
        if (!curManifestCanon.empty()) {
            std::error_code ec;
            const auto pCanon = std::filesystem::weakly_canonical(p, ec);
            if (!ec && pCanon == curManifestCanon) return true;
        }
        return !curGd.manifest_path.empty() && p == curGd.manifest_path;
    };

    // --- Header: Current project & active pack ---
    ImGui::TextDisabled("Project:");
    ImGui::SameLine();
    ImGui::TextUnformatted(editor->getName().c_str());
    if (!editor->getProjectFilePath().empty()) {
        ImGui::SameLine();
        ImGui::TextDisabled("(%s)", editor->getProjectFilePath().string().c_str());
    }

    ImGui::TextDisabled("Current pack:");
    ImGui::SameLine();
    if (!curVer.empty()) {
        ImGui::Text("%s %s", curGameName.c_str(), curVer.c_str());
    } else {
        ImGui::TextUnformatted(curGameName.c_str());
    }
    ImGui::SameLine();
    ImGui::TextDisabled("(id: %s)", curGameId.empty() ? "none" : curGameId.c_str());

    ImGui::Separator();

    // --- Target pack selection ---
    ImGui::Text("Select Target Game Data Pack:");
    ImGui::SameLine();
    ImGui::BeginDisabled(isAnalyzing || m_migrateModal.waitingForCopyDialog);
    if (ImGui::SmallButton("Rescan")) {
        cancelMigrationAnalyze();
        syncIconCacheWithSettings(/*forceRescan=*/true, /*invalidatePackCache=*/true);
        m_migrateModal.selectedPackageIdx = -1;
        m_migrateModal.clearPreview();
    }

    if (ImGui::Checkbox("Show packs from other games (different game ID)", &m_migrateModal.showOtherGames)) {
        if (!m_migrateModal.showOtherGames &&
            m_migrateModal.selectedPackageIdx >= 0 &&
            static_cast<size_t>(m_migrateModal.selectedPackageIdx) < m_cachedGameDataPackages.size()) {
            if (m_cachedGameDataPackages[static_cast<size_t>(m_migrateModal.selectedPackageIdx)].uuid != curGameId) {
                cancelMigrationAnalyze();
                m_migrateModal.selectedPackageIdx = -1;
                m_migrateModal.clearPreview();
            }
        }
    }

    std::vector<int> candidateIndices;
    for (int i = 0; i < static_cast<int>(m_cachedGameDataPackages.size()); ++i) {
        const auto& pkg = m_cachedGameDataPackages[static_cast<size_t>(i)];
        if (isCurrentPackage(pkg)) continue;
        if (!m_migrateModal.showOtherGames && !curGameId.empty() && pkg.uuid != curGameId) continue;
        candidateIndices.push_back(i);
    }

    if (m_migrateModal.selectedPackageIdx >= static_cast<int>(m_cachedGameDataPackages.size()) ||
        (m_migrateModal.selectedPackageIdx >= 0 &&
         std::find(candidateIndices.begin(), candidateIndices.end(), m_migrateModal.selectedPackageIdx) == candidateIndices.end())) {
        m_migrateModal.selectedPackageIdx = -1;
        m_migrateModal.clearPreview();
    }

    const float listH = std::max(110.0f, 130.0f * m_dpiScale);
    if (ImGui::BeginChild("##MigratePackList", ImVec2(0.0f, listH), true)) {
        if (candidateIndices.empty()) {
            ImGui::TextDisabled("No other game data packs found for '%s'.",
                                curGameId.empty() ? "this project" : curGameId.c_str());
            ImGui::TextWrapped("Place the target pack in %s and click Rescan, or enable 'Show packs from other games'.",
                               pathToUtf8(m_currentGameDataPath).c_str());
        } else {
            for (int idx : candidateIndices) {
                const auto& pkg = m_cachedGameDataPackages[static_cast<size_t>(idx)];
                const bool isSelected = (m_migrateModal.selectedPackageIdx == idx);
                const bool diffGameId = (!curGameId.empty() && pkg.uuid != curGameId);
                std::string rowLabel = pkg.gameName + "  —  " +
                    (pkg.dataVersion.empty() ? pkg.dataName : pkg.dataVersion);
                if (diffGameId) {
                    rowLabel += "  [different id: " + pkg.uuid + "]";
                }
                rowLabel += "##pkg_" + std::to_string(idx);
                if (ImGui::Selectable(rowLabel.c_str(), isSelected)) {
                    if (m_migrateModal.selectedPackageIdx != idx) {
                        cancelMigrationAnalyze();
                        m_migrateModal.selectedPackageIdx = idx;
                        m_migrateModal.clearPreview();
                    }
                }
            }
        }
    }
    ImGui::EndChild();
    ImGui::EndDisabled();

    const GameDataPackage* selectedPkg =
        (m_migrateModal.selectedPackageIdx >= 0 &&
         static_cast<size_t>(m_migrateModal.selectedPackageIdx) < m_cachedGameDataPackages.size())
            ? &m_cachedGameDataPackages[static_cast<size_t>(m_migrateModal.selectedPackageIdx)]
            : nullptr;
    const bool selectedDiffGameId =
        (selectedPkg != nullptr && !curGameId.empty() && selectedPkg->uuid != curGameId);

    if (selectedDiffGameId) {
        ImGui::PushStyleColor(ImGuiCol_Text, pal.statusWarning);
        ImGui::TextWrapped("Warning: Target pack has a different game ID ('%s' vs '%s'). "
                           "Recipes, machines, or resources without matching IDs/aliases will become UNRESOLVED.",
                           selectedPkg->uuid.c_str(), curGameId.c_str());
        ImGui::PopStyleColor();
    }

    // --- Options + explicit Analyze / Preview button (Decision M2 & M7) ---
    ImGui::BeginDisabled(isAnalyzing || m_migrateModal.waitingForCopyDialog);
    if (ImGui::Checkbox("Remap reordered recipe ports by resource", &m_migrateModal.remapReorderedPorts)) {
        cancelMigrationAnalyze();
        m_migrateModal.clearPreview();
    }
    ImGui::EndDisabled();
    ImGui::SameLine();

    const std::filesystem::path selectedManifest = selectedPkg ? resolvePkgManifest(*selectedPkg) : std::filesystem::path{};
    const bool previewMatchesSelection =
        !isAnalyzing &&
        selectedPkg != nullptr &&
        !m_migrateModal.analyzedManifestPath.empty() &&
        m_migrateModal.analyzedManifestPath == selectedManifest &&
        m_migrateModal.analyzedRemapPorts == m_migrateModal.remapReorderedPorts &&
        m_migrateModal.analyzedAllowOtherGameId == selectedDiffGameId &&
        m_migrateModal.previewResult.has_value() &&
        m_migrateModal.previewResult->ok;

    const float analyzeBtnW = 145.0f * m_dpiScale;
    const float availForAnalyze = ImGui::GetContentRegionAvail().x;
    if (availForAnalyze > analyzeBtnW) {
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + availForAnalyze - analyzeBtnW);
    }
    ImGui::BeginDisabled(isAnalyzing || selectedPkg == nullptr || m_migrateModal.waitingForCopyDialog);
    if (ImGui::Button("Analyze / Preview", ImVec2(analyzeBtnW, 0.0f))) {
        startMigrationAnalyze(editor, selectedManifest, m_migrateModal.remapReorderedPorts, selectedDiffGameId);
    }
    ImGui::EndDisabled();

    ImGui::Separator();

    // --- Impact Preview Pane ---
    const float footerReserveH = (editor->getProjectFilePath().empty() ? 42.0f : 68.0f) * m_dpiScale;
    const float previewH = std::max(120.0f, ImGui::GetContentRegionAvail().y - footerReserveH);
    bool cancelAnalysisClicked = false;
    if (ImGui::BeginChild("##MigratePreviewPane", ImVec2(0.0f, previewH), true)) {
        if (isAnalyzing) {
            std::string stageText;
            float progress = -1.0f;
            if (m_migrateAnalyzeJob && m_migrateAnalyzeJob->shared) {
                std::lock_guard<std::mutex> lock(m_migrateAnalyzeJob->shared->mutex);
                stageText = m_migrateAnalyzeJob->shared->stage;
                progress = m_migrateAnalyzeJob->shared->fraction;
            }
            const ImVec2 paneAvail = ImGui::GetContentRegionAvail();
            const float blockW = std::clamp(paneAvail.x - 40.0f * m_dpiScale, 180.0f * m_dpiScale, 380.0f * m_dpiScale);
            const float spinR = 13.0f * m_dpiScale;
            const float barH = std::max(5.0f, std::round(6.0f * m_dpiScale));
            const float estH = spinR * 2.0f + ImGui::GetTextLineHeightWithSpacing() * 2.5f +
                               barH + ImGui::GetFrameHeight() + 28.0f * m_dpiScale;
            const float sx = std::max(0.0f, (paneAvail.x - blockW) * 0.5f);
            const float sy = std::max(0.0f, (paneAvail.y - estH) * 0.45f);

            ImGui::SetCursorPos(ImVec2(sx, sy));
            ImGui::BeginGroup();
            ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + blockW);

            const float spinSlotH = spinR * 2.0f + 6.0f * m_dpiScale;
            const ImVec2 spinOrigin = ImGui::GetCursorScreenPos();
            ImGui::Dummy(ImVec2(blockW, spinSlotH));
            if (ImDrawList* dl = ImGui::GetWindowDrawList()) {
                const float angle = static_cast<float>(std::fmod(ImGui::GetTime() * 4.5, 6.283185307179586));
                ui_icons::drawSpinner(
                    dl,
                    ImVec2(spinOrigin.x + blockW * 0.5f, spinOrigin.y + spinSlotH * 0.5f),
                    spinR,
                    ImGui::GetColorU32(pal.accent),
                    angle,
                    std::max(1.8f, 2.2f * m_dpiScale));
            }

            std::string stageLine = stageText.empty() ? "Analyzing target pack..." : stageText;
            if (progress >= 0.0f) {
                char pctBuf[16];
                std::snprintf(pctBuf, sizeof(pctBuf), " (%.0f%%)", std::round(std::clamp(progress, 0.0f, 1.0f) * 100.0f));
                stageLine += pctBuf;
            }
            const ImVec2 stageSz = ImGui::CalcTextSize(stageLine.c_str());
            if (stageSz.x < blockW) {
                ImGui::SetCursorPosX(sx + (blockW - stageSz.x) * 0.5f);
            }
            ImGui::TextColored(pal.textPrimary, "%s", stageLine.c_str());
            ImGui::Spacing();

            const ImVec2 barPos = ImGui::GetCursorScreenPos();
            ImGui::Dummy(ImVec2(blockW, barH));
            drawThemedProgressBar(ImGui::GetWindowDrawList(), barPos, blockW, barH, progress, ImGui::GetTime(), pal);
            ImGui::Spacing();
            ImGui::Spacing();

            const float cancelW = 130.0f * m_dpiScale;
            ImGui::SetCursorPosX(sx + std::max(0.0f, (blockW - cancelW) * 0.5f));
            if (ImGui::Button("Cancel Analysis", ImVec2(cancelW, 0.0f))) {
                cancelAnalysisClicked = true;
            }

            ImGui::PopTextWrapPos();
            ImGui::EndGroup();
        } else if (!m_migrateModal.loadError.empty()) {
            ImGui::PushStyleColor(ImGuiCol_Text, pal.statusError);
            ImGui::TextUnformatted("Failed to analyze target pack:");
            ImGui::TextWrapped("%s", m_migrateModal.loadError.c_str());
            ImGui::PopStyleColor();
        } else if (!previewMatchesSelection) {
            ImGui::TextDisabled("Select a target pack above and click 'Analyze / Preview' to inspect migration impact before applying changes.");
        } else {
            const MigrationReport& rep = m_migrateModal.previewResult->report;
            if (rep.hasErrors()) {
                ImGui::PushStyleColor(ImGuiCol_Text, pal.statusError);
                ImGui::TextWrapped("Migration has issues: %zu newly unresolved node(s), %zu broken/inactive wire(s). "
                                   "All unresolved items are preserved safely so you can repair them with 'Replace Recipe...'.",
                                   rep.newly_unresolved_nodes, rep.broken_wires.size());
                ImGui::PopStyleColor();
            } else if (rep.hasWarnings()) {
                ImGui::PushStyleColor(ImGuiCol_Text, pal.statusWarning);
                ImGui::TextWrapped("Migration ready with warnings (%zu remapped port(s), %zu machine fallback(s), %zu preserved param/global(s)).",
                                   rep.remapped_ports.size(),
                                   rep.machine_fallbacks.size(),
                                   rep.unknown_params_preserved + rep.unknown_globals_preserved);
                ImGui::PopStyleColor();
            } else {
                ImGui::PushStyleColor(ImGuiCol_Text, pal.statusOk);
                ImGui::TextWrapped("Clean migration — all %zu node(s) and wires resolved cleanly.", rep.total_nodes);
                ImGui::PopStyleColor();
            }

            ImGui::Spacing();
            if (ImGui::BeginTable("##MigrateSummaryTable", 2, ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_RowBg)) {
                auto addRow = [](const char* label, size_t val) {
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::TextDisabled("%s", label);
                    ImGui::TableNextColumn();
                    ImGui::Text("%zu", val);
                };
                addRow("Total nodes", rep.total_nodes);
                addRow("Resolved unchanged", rep.resolved_unchanged);
                if (rep.resolved_via_alias > 0) addRow("Resolved via ID aliases", rep.resolved_via_alias);
                if (rep.newly_resolved_nodes > 0) addRow("Previously unresolved -> recovered", rep.newly_resolved_nodes);
                if (rep.newly_unresolved_nodes > 0) addRow("Newly unresolved nodes", rep.newly_unresolved_nodes);
                if (rep.still_unresolved_nodes > 0) addRow("Pre-existing unresolved nodes", rep.still_unresolved_nodes);
                if (!rep.remapped_ports.empty()) addRow("Reordered ports remapped", rep.remapped_ports.size());
                if (!rep.machine_fallbacks.empty()) addRow("Machine fallbacks", rep.machine_fallbacks.size());
                if (!rep.broken_wires.empty()) addRow("Broken / inactive wires", rep.broken_wires.size());
                if (rep.removed_port_slots > 0) addRow("Removed port slots (preserved inactive)", rep.removed_port_slots);
                if (rep.added_port_slots > 0) addRow("Newly added port slots", rep.added_port_slots);
                if (rep.unknown_params_preserved > 0) addRow("Unknown node params preserved", rep.unknown_params_preserved);
                if (rep.unknown_globals_preserved > 0) addRow("Unknown project globals preserved", rep.unknown_globals_preserved);
                if (rep.preferred_machines_aliased > 0) addRow("Preferred machines resolved via alias", rep.preferred_machines_aliased);
                if (rep.preferred_machines_dropped > 0) addRow("Preferred machines removed", rep.preferred_machines_dropped);
                ImGui::EndTable();
            }

            ImGui::Spacing();

            if (!rep.unresolved_nodes.empty()) {
                const std::string hdr = "Unresolved Nodes (" + std::to_string(rep.unresolved_nodes.size()) + ")###mig_unres";
                if (ImGui::CollapsingHeader(hdr.c_str(), ImGuiTreeNodeFlags_DefaultOpen)) {
                    if (ImGui::BeginTable("##UnresNodesTbl", 4, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
                        ImGui::TableSetupColumn("Node", ImGuiTableColumnFlags_WidthStretch, 0.25f);
                        ImGui::TableSetupColumn("Subgraph", ImGuiTableColumnFlags_WidthStretch, 0.20f);
                        ImGui::TableSetupColumn("Missing ID(s)", ImGuiTableColumnFlags_WidthStretch, 0.40f);
                        ImGui::TableSetupColumn("Status", ImGuiTableColumnFlags_WidthStretch, 0.15f);
                        ImGui::TableHeadersRow();
                        for (const auto& u : rep.unresolved_nodes) {
                            ImGui::TableNextRow();
                            ImGui::TableNextColumn();
                            ImGui::TextUnformatted(u.node.node_name.c_str());
                            ImGui::TableNextColumn();
                            ImGui::TextDisabled("%s", u.node.subgraph_path.c_str());
                            ImGui::TableNextColumn();
                            if (u.kind != NodeKind::Recipe) {
                                ImGui::Text("resource: %s", u.resource_key.c_str());
                            } else {
                                std::string detail;
                                if (!u.recipe_key.empty()) detail += "recipe: " + u.recipe_key;
                                if (!u.machine_key.empty()) {
                                    if (!detail.empty()) detail += ", ";
                                    detail += "machine: " + u.machine_key;
                                }
                                ImGui::TextUnformatted(detail.c_str());
                            }
                            ImGui::TableNextColumn();
                            ImGui::TextUnformatted(u.was_already_unresolved ? "Existing" : "New");
                        }
                        ImGui::EndTable();
                    }
                }
            }

            if (!rep.remapped_ports.empty()) {
                const std::string hdr = "Remapped Ports (" + std::to_string(rep.remapped_ports.size()) + ")###mig_remap";
                if (ImGui::CollapsingHeader(hdr.c_str())) {
                    if (ImGui::BeginTable("##RemapPortsTbl", 4, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
                        ImGui::TableSetupColumn("Node");
                        ImGui::TableSetupColumn("Old Slot");
                        ImGui::TableSetupColumn("New Slot");
                        ImGui::TableSetupColumn("Resource");
                        ImGui::TableHeadersRow();
                        for (const auto& rp : rep.remapped_ports) {
                            ImGui::TableNextRow();
                            ImGui::TableNextColumn();
                            ImGui::TextUnformatted(rp.node.node_name.c_str());
                            ImGui::TableNextColumn();
                            ImGui::TextUnformatted(rp.old_slot_key.c_str());
                            ImGui::TableNextColumn();
                            ImGui::TextUnformatted(rp.new_slot_key.c_str());
                            ImGui::TableNextColumn();
                            ImGui::TextUnformatted(rp.resource_key.c_str());
                        }
                        ImGui::EndTable();
                    }
                }
            }

            if (!rep.machine_fallbacks.empty()) {
                const std::string hdr = "Machine Fallbacks (" + std::to_string(rep.machine_fallbacks.size()) + ")###mig_mach";
                if (ImGui::CollapsingHeader(hdr.c_str())) {
                    if (ImGui::BeginTable("##MachFallbackTbl", 3, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
                        ImGui::TableSetupColumn("Node");
                        ImGui::TableSetupColumn("Old Machine");
                        ImGui::TableSetupColumn("New Machine");
                        ImGui::TableHeadersRow();
                        for (const auto& mf : rep.machine_fallbacks) {
                            ImGui::TableNextRow();
                            ImGui::TableNextColumn();
                            ImGui::TextUnformatted(mf.node.node_name.c_str());
                            ImGui::TableNextColumn();
                            ImGui::TextUnformatted(mf.old_machine_key.c_str());
                            ImGui::TableNextColumn();
                            ImGui::TextUnformatted(mf.new_machine_key.c_str());
                        }
                        ImGui::EndTable();
                    }
                }
            }

            if (!rep.broken_wires.empty()) {
                const std::string hdr = "Broken / Inactive Wires (" + std::to_string(rep.broken_wires.size()) + ")###mig_wires";
                if (ImGui::CollapsingHeader(hdr.c_str())) {
                    if (ImGui::BeginTable("##BrokenWiresTbl", 4, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
                        ImGui::TableSetupColumn("From");
                        ImGui::TableSetupColumn("To");
                        ImGui::TableSetupColumn("Resources");
                        ImGui::TableSetupColumn("State");
                        ImGui::TableHeadersRow();
                        for (const auto& bw : rep.broken_wires) {
                            ImGui::TableNextRow();
                            ImGui::TableNextColumn();
                            ImGui::TextUnformatted(bw.from_node_name.c_str());
                            ImGui::TableNextColumn();
                            ImGui::TextUnformatted(bw.to_node_name.c_str());
                            ImGui::TableNextColumn();
                            ImGui::Text("%s -> %s",
                                        bw.from_resource.empty() ? "?" : bw.from_resource.c_str(),
                                        bw.to_resource.empty() ? "?" : bw.to_resource.c_str());
                            ImGui::TableNextColumn();
                            ImGui::TextUnformatted(bw.state == WireState::INVALID ? "INVALID" : "INACTIVE");
                        }
                        ImGui::EndTable();
                    }
                }
            }

            if (!rep.warnings.empty()) {
                const std::string hdr = "Load Warnings (" + std::to_string(rep.warnings.size()) + ")###mig_warns";
                if (ImGui::CollapsingHeader(hdr.c_str())) {
                    for (const auto& w : rep.warnings) {
                        ImGui::BulletText("%s", w.c_str());
                    }
                }
            }
        }
    }
    ImGui::EndChild();
    if (cancelAnalysisClicked) {
        cancelMigrationAnalyze();
    }

    // --- Footer: Backup option + Migrate / Migrate & Save Copy... / Cancel ---
    std::error_code fileExEc;
    const bool hasFileOnDisk = !editor->getProjectFilePath().empty() &&
                               std::filesystem::exists(editor->getProjectFilePath(), fileExEc) && !fileExEc;
    if (hasFileOnDisk) {
        const std::filesystem::path sampleBak = ProjectMigrator::buildBackupPath(editor->getProjectFilePath(), curVer);
        const std::string bakLabel = "Create backup (" + sampleBak.filename().string() + ") before first save";
        ImGui::Checkbox(bakLabel.c_str(), &m_migrateModal.createBackupBeforeSave);
    }

    const bool canApply = previewMatchesSelection && !isAnalyzing && !m_migrateModal.waitingForCopyDialog;
    bool triggerInPlaceMigrate = false;

    ImGui::BeginDisabled(!canApply);
    if (ImGui::Button("Migrate", ImVec2(110.0f * m_dpiScale, 0.0f))) {
        triggerInPlaceMigrate = true;
        ImGui::CloseCurrentPopup();
    }
    ImGui::SameLine();
    if (ImGui::Button("Migrate & Save Copy...", ImVec2(175.0f * m_dpiScale, 0.0f))) {
        m_migrateModal.pendingCopyTargetManifest = selectedManifest;
        m_migrateModal.waitingForCopyDialog = true;

        const std::filesystem::path defaultCopyPath = ProjectMigrator::buildCopyDefaultPath(
            editor->getProjectFilePath(),
            m_migrateModal.previewResult->report.target_data_version);
        const std::string defaultDir = defaultCopyPath.parent_path().string();
        const std::string defaultName = defaultCopyPath.filename().string();

        {
            std::lock_guard<std::mutex> lock(m_migrateCopyDialogState->mutex);
            m_migrateCopyDialogState->isRunning = true;
            m_migrateCopyDialogState->resultPath.clear();
            m_migrateCopyDialogState->errorMessage.clear();
            m_migrateCopyDialogState->hasError = false;
            m_migrateCopyDialogState->isCancelled = false;
        }
        auto state = m_migrateCopyDialogState;
        auto alive = m_appAlive;
        std::thread([state, alive, defaultDir, defaultName]() {
            nfdu8char_t* outPath = nullptr;
            nfdsavedialogu8args_t args = {0};
            nfdu8filteritem_t filters[1] = { { "Factory Planner Project", "fpp" } };
            args.filterList = filters;
            args.filterCount = 1;
            if (!defaultDir.empty()) {
                args.defaultPath = defaultDir.c_str();
            }
            if (!defaultName.empty()) {
                args.defaultName = defaultName.c_str();
            }

            nfdresult_t res = NFD_SaveDialogU8_With(&outPath, &args);

            if (alive && !alive->load()) {
                if (res == NFD_OKAY && outPath) {
                    NFD_FreePathU8(outPath);
                }
                std::lock_guard<std::mutex> threadLock(state->mutex);
                state->isRunning = false;
                return;
            }

            std::lock_guard<std::mutex> lock(state->mutex);
            if (res == NFD_OKAY && outPath) {
                state->resultPath = outPath;
                NFD_FreePathU8(outPath);
            } else if (res == NFD_CANCEL) {
                state->isCancelled = true;
            } else {
                state->hasError = true;
                state->errorMessage = "An error occurred while opening the save dialog.";
            }
            state->isRunning = false;
        }).detach();
    }
    ImGui::EndDisabled();

    ImGui::SameLine();
    if (ImGui::Button("Cancel", ImVec2(95.0f * m_dpiScale, 0.0f))) {
        cancelMigrationAnalyze();
        m_migrateModal = MigratePackModalState{};
        m_showMigratePackModal = false;
        ImGui::CloseCurrentPopup();
    }

    if (!modalOpen && !triggerInPlaceMigrate) {
        cancelMigrationAnalyze();
        m_migrateModal = MigratePackModalState{};
        m_showMigratePackModal = false;
        ImGui::CloseCurrentPopup();
    }

    ImGui::EndPopup();

    if (triggerInPlaceMigrate && m_migrateModal.previewResult.has_value()) {
        MigrationResult toApply = std::move(*m_migrateModal.previewResult);
        std::shared_ptr<const LoadedPack> targetPack = std::move(m_migrateModal.analyzedTargetPack);
        const bool wantBackup = hasFileOnDisk && m_migrateModal.createBackupBeforeSave;
        cancelMigrationAnalyze();
        m_migrateModal = MigratePackModalState{};
        m_showMigratePackModal = false;
        migrateEditorInPlace(editor, std::move(toApply), wantBackup, std::move(targetPack));
    }
}