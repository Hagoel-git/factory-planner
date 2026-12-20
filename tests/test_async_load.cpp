#define IMGUI_DEFINE_MATH_OPERATORS
#include <gtest/gtest.h>

#include "app/Application.h"
#include "common/FilesystemUtils.h"
#include "core/data/GameDataLoader.h"
#include "core/graph/FactoryGraph.h"
#include "editor/factory_planner/FactoryNodeEditor.h"
#include "services/GameDataCache.h"
#include "services/NotificationManager.h"
#include "services/ProjectIo.h"
#include "services/RecentFiles.h"
#include "services/SessionManager.h"
#include "services/SettingsManager.h"

#include <GLFW/glfw3.h>
#include <imgui.h>
#include <imgui_internal.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace {

fs::path satisfactoryTestManifest() {
    return fs::path(FP_TEST_DATA_DIR) / "satisfactory" / "game.json";
}

bool writeTextFile(const fs::path& path, const std::string& content) {
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    if (!ofs) return false;
    ofs << content;
    return static_cast<bool>(ofs);
}

bool saveMinimalSatisfactoryProject(const fs::path& projPath,
                                    const SubgraphCamera* rootCam = nullptr) {
    auto acq = GameDataCache::instance().acquire(satisfactoryTestManifest());
    if (!acq.ok || !acq.pack || !acq.pack->game_data) {
        return false;
    }
    FactoryGraph graph(acq.pack->game_data);
    if (!acq.pack->game_data->recipes.empty()) {
        const auto& rec = acq.pack->game_data->recipes.front();
        const std::string machineId = rec.compatible_machine_ids.empty()
            ? std::string{}
            : rec.compatible_machine_ids.front();
        graph.addNode(rec.name, rec.id, machineId);
    }
    return ProjectIO::saveProject(projPath, graph, nullptr, rootCam);
}

} // namespace

class AsyncLoadTest : public ::testing::Test {
protected:
    fs::path tempRoot;
    ImGuiContext* m_imguiContext = nullptr;
    AppSettings m_savedSettings;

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
        tempRoot = fs::temp_directory_path() /
            ("fp_async_load_test_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        fs::create_directories(tempRoot);

        m_imguiContext = ImGui::CreateContext();
        ImGui::SetCurrentContext(m_imguiContext);
        ImGuiIO& io = ImGui::GetIO();
        io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasVtxOffset;
        io.IniFilename = nullptr;
        io.DisplaySize = ImVec2(1280, 720);
        io.DeltaTime = 1.0f / 60.0f;
        unsigned char* pixels = nullptr;
        int w = 0, h = 0;
        io.Fonts->GetTexDataAsRGBA32(&pixels, &w, &h);

        SettingsManager::instance().load();
        m_savedSettings = SettingsManager::instance().getSettings();

        AppSettings s = m_savedSettings;
        s.restorePreviousSession = false;
        s.gameDataPath = fs::path(FP_TEST_DATA_DIR);
        SettingsManager::instance().setSettings(s);
        SettingsManager::instance().save();

        SessionState emptySession;
        SessionManager::instance().setSessionState(emptySession);
        SessionManager::instance().save();

        Application::setDefaultAsyncLoadingEnabled(true);
        GameDataCache::instance().setPreLoadHookForTesting(nullptr);
        GameDataCache::instance().invalidateAll();
        GameDataCache::instance().resetStats();
        NotificationManager::instance().clearNotifications();
        NotificationManager::instance().setWakeupCallback(nullptr);
    }

    void TearDown() override {
        GameDataCache::instance().setPreLoadHookForTesting(nullptr);
        GameDataCache::instance().invalidateAll();
        NotificationManager::instance().setWakeupCallback(nullptr);
        NotificationManager::instance().clearNotifications();

        SettingsManager::instance().setSettings(m_savedSettings);
        SettingsManager::instance().save();

        SessionState emptySession;
        SessionManager::instance().setSessionState(emptySession);
        SessionManager::instance().save();

        if (m_imguiContext) {
            ImGui::DestroyContext(m_imguiContext);
            m_imguiContext = nullptr;
        }
        std::error_code ec;
        fs::remove_all(tempRoot, ec);
    }

    void drawFrame(Application& app) {
        ImGuiIO& io = ImGui::GetIO();
        io.DisplaySize = ImVec2(1280.0f, 720.0f);
        io.DeltaTime = 1.0f / 60.0f;
        ImGui::NewFrame();
        app.draw();
        ImGui::Render();
    }

    // Friend helpers for inspecting private migration modal state in tests
    void openNewProjectDialog(Application& app) { app.m_showNewProjectDialog = true; }
    void closeNewProjectDialog(Application& app) { app.m_showNewProjectDialog = false; }
    void openMigrateModal(Application& app) { app.openMigratePackModal(); }

    void startMigrationAnalyze(Application& app,
                               FactoryNodeEditor* editor,
                               const fs::path& manifest,
                               bool remapPorts = true,
                               bool allowOtherGame = false) {
        app.startMigrationAnalyze(editor, manifest, remapPorts, allowOtherGame);
    }

    bool hasMigratePreview(const Application& app) const {
        return app.m_migrateModal.previewResult.has_value() && app.m_migrateModal.previewResult->ok;
    }

    std::string getMigrateLoadError(const Application& app) const {
        return app.m_migrateModal.loadError;
    }

    std::shared_ptr<const LoadedPack> getMigrateAnalyzedPack(const Application& app) const {
        return app.m_migrateModal.analyzedTargetPack;
    }

    MigrationResult takeMigratePreviewResult(Application& app) {
        MigrationResult res = std::move(*app.m_migrateModal.previewResult);
        app.m_migrateModal.previewResult.reset();
        return res;
    }

    void clearMigrateModalState(Application& app) {
        app.m_migrateModal.clearPreview();
        app.m_showMigratePackModal = false;
    }
};

TEST_F(AsyncLoadTest, AsyncNewProjectShowsPlaceholderThenCreatesFileAndCommits) {
    std::mutex gateMutex;
    std::condition_variable gateCv;
    bool hookEntered = false;
    bool releaseGate = false;

    GameDataCache::instance().setPreLoadHookForTesting(
        [&](const fs::path&, const std::atomic<bool>*) {
            std::unique_lock<std::mutex> lock(gateMutex);
            hookEntered = true;
            gateCv.notify_all();
            gateCv.wait(lock, [&]() { return releaseGate; });
        });

    std::atomic<int> wakeupCount{0};
    NotificationManager::instance().setWakeupCallback([&]() {
        wakeupCount.fetch_add(1, std::memory_order_relaxed);
    });

    Application app;
    ASSERT_TRUE(app.isAsyncLoadingEnabled());

    const fs::path newProjPath = tempRoot / "brand_new.fpp";
    ASSERT_FALSE(fs::exists(newProjPath));

    app.createNewEditor(satisfactoryTestManifest(), newProjPath, "BrandNew", /*addToRecent=*/true);
    EXPECT_EQ(app.getPendingLoadCount(), 1u);
    EXPECT_EQ(app.getEditorCount(), 0u);
    EXPECT_TRUE(app.hasActiveAnimations());
    EXPECT_FALSE(app.shouldShowNoGameDataNotice());

    // Wait until background thread reaches pack load
    {
        std::unique_lock<std::mutex> lock(gateMutex);
        ASSERT_TRUE(gateCv.wait_for(lock, std::chrono::seconds(5), [&]() { return hookEntered; }));
    }

    // Draw frame while still loading: placeholder tab renders without crash
    drawFrame(app);
    EXPECT_EQ(app.getPendingLoadCount(), 1u);
    EXPECT_EQ(app.getEditorCount(), 0u);

    // Release gate and wait for completion
    {
        std::lock_guard<std::mutex> lock(gateMutex);
        releaseGate = true;
    }
    gateCv.notify_all();
    GameDataCache::instance().setPreLoadHookForTesting(nullptr);

    app.waitForPendingLoads();
    drawFrame(app);

    EXPECT_EQ(app.getPendingLoadCount(), 0u);
    ASSERT_EQ(app.getEditorCount(), 1u);
    EXPECT_EQ(app.getActiveEditorIndex(), 0);
    EXPECT_TRUE(fs::exists(newProjPath));
    EXPECT_GT(wakeupCount.load(), 0);

    FactoryNodeEditor* ed = app.getEditor(0);
    ASSERT_NE(ed, nullptr);
    EXPECT_NE(ed->getLoadedPack(), nullptr);
    EXPECT_NE(ed->getRecipeSearchIndex(), nullptr);
    EXPECT_EQ(ed->getRecipeSearchIndex().get(), ed->getLoadedPack()->recipe_search_index.get());

    // Verify progress notification transitioned to Success (no lingering Progress entries)
    const auto summary = NotificationManager::instance().getSummary();
    EXPECT_EQ(summary.activeProgressCount, 0u);
}

TEST_F(AsyncLoadTest, AsyncOpenExistingProjectReplacesPlaceholderInSameDockSlot) {
    const fs::path projPath = tempRoot / "existing.fpp";
    SubgraphCamera savedCam{Vec2{123.0f, -45.0f}, 0.75f, /*initialized=*/true};
    ASSERT_TRUE(saveMinimalSatisfactoryProject(projPath, &savedCam));

    // Invalidate cache so opening triggers a fresh background load we can pause on
    GameDataCache::instance().invalidateAll();

    std::mutex gateMutex;
    std::condition_variable gateCv;
    bool hookEntered = false;
    bool releaseGate = false;
    GameDataCache::instance().setPreLoadHookForTesting(
        [&](const fs::path&, const std::atomic<bool>*) {
            std::unique_lock<std::mutex> lock(gateMutex);
            hookEntered = true;
            gateCv.notify_all();
            gateCv.wait(lock, [&]() { return releaseGate; });
        });

    Application app;
    app.createNewEditor("", projPath, "Existing", /*addToRecent=*/false);
    ASSERT_EQ(app.getPendingLoadCount(), 1u);

    {
        std::unique_lock<std::mutex> lock(gateMutex);
        ASSERT_TRUE(gateCv.wait_for(lock, std::chrono::seconds(5), [&]() { return hookEntered; }));
    }

    // Draw placeholder tab and capture its ImGui window ID & DockId
    drawFrame(app);
    drawFrame(app);

    std::error_code ec;
    const std::string canonId = fs::weakly_canonical(projPath, ec).string();
    const std::string placeholderName = "Existing (Loading...)###" + canonId;
    ImGuiWindow* placeholderWin = ImGui::FindWindowByName(placeholderName.c_str());
    ASSERT_NE(placeholderWin, nullptr) << "Expected placeholder window '" << placeholderName << "'";
    const ImGuiID placeholderId = placeholderWin->ID;
    const ImGuiID placeholderDockId = placeholderWin->DockId;
    EXPECT_NE(placeholderDockId, 0u);

    // Release pack load and wait for handoff
    {
        std::lock_guard<std::mutex> lock(gateMutex);
        releaseGate = true;
    }
    gateCv.notify_all();
    GameDataCache::instance().setPreLoadHookForTesting(nullptr);

    app.waitForPendingLoads();
    drawFrame(app);

    ASSERT_EQ(app.getPendingLoadCount(), 0u);
    ASSERT_EQ(app.getEditorCount(), 1u);

    const std::string editorName = "Existing###" + canonId;
    ImGuiWindow* editorWin = ImGui::FindWindowByName(editorName.c_str());
    ASSERT_NE(editorWin, nullptr) << "Expected handed-off editor window '" << editorName << "'";
    // Same ###<canonPath> ID => ImGui kept the exact same window handle and dock slot!
    EXPECT_EQ(editorWin->ID, placeholderId);
    EXPECT_EQ(editorWin->DockId, placeholderDockId);

    FactoryNodeEditor* ed = app.getEditor(0);
    ASSERT_NE(ed, nullptr);
    EXPECT_EQ(ed->getGraph()->getNodes().size(), 1u);
    EXPECT_FLOAT_EQ(ed->getRootCamera().scroll.x, 123.0f);
    EXPECT_FLOAT_EQ(ed->getRootCamera().scroll.y, -45.0f);
    EXPECT_FLOAT_EQ(ed->getRootCamera().zoom, 0.75f);
}

TEST_F(AsyncLoadTest, DuplicateOpenRejectedWhileProjectIsLoading) {
    const fs::path projPath = tempRoot / "dup_load.fpp";
    ASSERT_TRUE(saveMinimalSatisfactoryProject(projPath));
    GameDataCache::instance().invalidateAll();

    std::mutex gateMutex;
    std::condition_variable gateCv;
    bool hookEntered = false;
    bool releaseGate = false;
    GameDataCache::instance().setPreLoadHookForTesting(
        [&](const fs::path&, const std::atomic<bool>*) {
            std::unique_lock<std::mutex> lock(gateMutex);
            hookEntered = true;
            gateCv.notify_all();
            gateCv.wait(lock, [&]() { return releaseGate; });
        });

    Application app;
    app.createNewEditor("", projPath, "DupLoad", false);
    ASSERT_EQ(app.getPendingLoadCount(), 1u);

    {
        std::unique_lock<std::mutex> lock(gateMutex);
        ASSERT_TRUE(gateCv.wait_for(lock, std::chrono::seconds(5), [&]() { return hookEntered; }));
    }

    // Attempting to open the same project while it is still loading must be rejected.
    EXPECT_FALSE(app.validateNewEditor("DupLoad", projPath));
    app.createNewEditor("", projPath, "DupLoad", false);
    EXPECT_EQ(app.getPendingLoadCount(), 1u);

    {
        std::lock_guard<std::mutex> lock(gateMutex);
        releaseGate = true;
    }
    gateCv.notify_all();
    GameDataCache::instance().setPreLoadHookForTesting(nullptr);

    app.waitForPendingLoads();
    EXPECT_EQ(app.getEditorCount(), 1u);
}

TEST_F(AsyncLoadTest, CancelPendingLoadMidFlightAbortsAndAllowsReopen) {
    const fs::path projPath = tempRoot / "cancel_me.fpp";
    ASSERT_TRUE(saveMinimalSatisfactoryProject(projPath));
    GameDataCache::instance().invalidateAll();

    std::mutex gateMutex;
    std::condition_variable gateCv;
    bool hookEntered = false;
    bool hookExited = false;
    std::atomic<bool> observedCancel{false};

    GameDataCache::instance().setPreLoadHookForTesting(
        [&](const fs::path&, const std::atomic<bool>* cancelFlag) {
            {
                std::lock_guard<std::mutex> lock(gateMutex);
                hookEntered = true;
            }
            gateCv.notify_all();
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (std::chrono::steady_clock::now() < deadline) {
                if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) {
                    observedCancel.store(true, std::memory_order_relaxed);
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            {
                std::lock_guard<std::mutex> lock(gateMutex);
                hookExited = true;
            }
            gateCv.notify_all();
        });

    Application app;
    app.createNewEditor("", projPath, "CancelMe", false);
    ASSERT_EQ(app.getPendingLoadCount(), 1u);

    {
        std::unique_lock<std::mutex> lock(gateMutex);
        ASSERT_TRUE(gateCv.wait_for(lock, std::chrono::seconds(5), [&]() { return hookEntered; }));
    }

    const auto ids = app.getPendingLoadIds();
    ASSERT_EQ(ids.size(), 1u);
    EXPECT_TRUE(app.cancelPendingLoad(ids[0]));

    // Placeholder disappears immediately (non-blocking cancel)
    EXPECT_EQ(app.getPendingLoadCount(), 0u);
    EXPECT_EQ(NotificationManager::instance().getSummary().activeProgressCount, 0u);

    app.waitForPendingLoads();
    {
        std::unique_lock<std::mutex> lock(gateMutex);
        ASSERT_TRUE(gateCv.wait_for(lock, std::chrono::seconds(5), [&]() { return hookExited; }));
    }
    EXPECT_TRUE(observedCancel.load());
    EXPECT_EQ(app.getEditorCount(), 0u);

    // Clear hook and reopen the exact same path -> succeeds cleanly
    GameDataCache::instance().setPreLoadHookForTesting(nullptr);
    app.createNewEditor("", projPath, "CancelMe", false);
    app.waitForPendingLoads();
    EXPECT_EQ(app.getEditorCount(), 1u);
}

TEST_F(AsyncLoadTest, InvalidProjectFileReportsErrorNotificationCleanly) {
    const fs::path badPath = tempRoot / "corrupted.fpp";
    ASSERT_TRUE(writeTextFile(badPath, "{ not valid json !!!"));

    Application app;
    NotificationManager::instance().clearNotifications();

    app.createNewEditor("", badPath, "Corrupted", false);
    app.waitForPendingLoads();

    EXPECT_EQ(app.getPendingLoadCount(), 0u);
    EXPECT_EQ(app.getEditorCount(), 0u);
    const auto summary = NotificationManager::instance().getSummary();
    EXPECT_EQ(summary.activeProgressCount, 0u);
    EXPECT_TRUE(summary.hasUnreadError);

    const auto notifs = NotificationManager::instance().getNotificationsSnapshot();
    ASSERT_FALSE(notifs.empty());
    bool foundError = false;
    for (const auto& n : notifs) {
        if (n.type == NotificationType::Error && n.title == "Error Loading Project") {
            foundError = true;
            EXPECT_FALSE(n.message.empty());
        }
    }
    EXPECT_TRUE(foundError);
}

TEST_F(AsyncLoadTest, SessionRestoreMultiTabSharesSinglePackLoadAndPreservesOrder) {
    const fs::path projAlpha = tempRoot / "alpha.fpp";
    const fs::path projBeta = tempRoot / "beta.fpp";
    const fs::path projGamma = tempRoot / "gamma.fpp";
    ASSERT_TRUE(saveMinimalSatisfactoryProject(projAlpha));
    ASSERT_TRUE(saveMinimalSatisfactoryProject(projBeta));
    ASSERT_TRUE(saveMinimalSatisfactoryProject(projGamma));

    // Persist a 3-tab session with tab #1 (beta) active.
    SessionState session;
    session.openProjectPaths = {projAlpha, projBeta, projGamma};
    session.activeProjectIndex = 1;
    SessionManager::instance().setSessionState(session);
    SessionManager::instance().save();

    AppSettings s = SettingsManager::instance().getSettings();
    s.restorePreviousSession = true;
    SettingsManager::instance().setSettings(s);
    SettingsManager::instance().save();

    // Force fresh pack load and synchronize so all 3 tabs attach to the same in-flight pack load.
    GameDataCache::instance().invalidateAll();
    GameDataCache::instance().resetStats();

    std::mutex gateMutex;
    std::condition_variable gateCv;
    bool hookEntered = false;
    bool releaseGate = false;
    GameDataCache::instance().setPreLoadHookForTesting(
        [&](const fs::path&, const std::atomic<bool>*) {
            std::unique_lock<std::mutex> lock(gateMutex);
            hookEntered = true;
            gateCv.notify_all();
            gateCv.wait(lock, [&]() { return releaseGate; });
        });

    Application app;
    ASSERT_EQ(app.getPendingLoadCount(), 3u);
    ASSERT_EQ(app.getEditorCount(), 0u);

    {
        std::unique_lock<std::mutex> lock(gateMutex);
        ASSERT_TRUE(gateCv.wait_for(lock, std::chrono::seconds(5), [&]() { return hookEntered; }));
    }

    // Draw placeholder tabs in saved order before releasing
    drawFrame(app);

    {
        std::lock_guard<std::mutex> lock(gateMutex);
        releaseGate = true;
    }
    gateCv.notify_all();
    GameDataCache::instance().setPreLoadHookForTesting(nullptr);

    app.waitForPendingLoads();
    drawFrame(app);

    ASSERT_EQ(app.getPendingLoadCount(), 0u);
    ASSERT_EQ(app.getEditorCount(), 3u);

    // Exact saved tab order preserved regardless of thread completion order
    EXPECT_EQ(app.getEditor(0)->getName(), "alpha");
    EXPECT_EQ(app.getEditor(1)->getName(), "beta");
    EXPECT_EQ(app.getEditor(2)->getName(), "gamma");
    EXPECT_EQ(app.getActiveEditorIndex(), 1);

    // All 3 tabs share the exact same GameData & RecipeSearchIndex instance loaded ONCE!
    const auto* idx0 = app.getEditor(0)->getRecipeSearchIndex().get();
    const auto* idx1 = app.getEditor(1)->getRecipeSearchIndex().get();
    const auto* idx2 = app.getEditor(2)->getRecipeSearchIndex().get();
    ASSERT_NE(idx0, nullptr);
    EXPECT_EQ(idx0, idx1);
    EXPECT_EQ(idx1, idx2);

    const auto stats = GameDataCache::instance().stats();
    EXPECT_EQ(stats.loads_started, 1u);
}

TEST_F(AsyncLoadTest, QuitMidLoadCancelsWorkersAndPreservesPendingTabsInSession) {
    const fs::path tab1 = tempRoot / "tab1.fpp";
    const fs::path tab2 = tempRoot / "tab2.fpp";
    ASSERT_TRUE(saveMinimalSatisfactoryProject(tab1));
    ASSERT_TRUE(saveMinimalSatisfactoryProject(tab2));

    GameDataCache::instance().invalidateAll();

    std::mutex gateMutex;
    std::condition_variable gateCv;
    bool hookEntered = false;
    bool hookExited = false;
    std::atomic<bool> observedCancel{false};

    GameDataCache::instance().setPreLoadHookForTesting(
        [&](const fs::path&, const std::atomic<bool>* cancelFlag) {
            {
                std::lock_guard<std::mutex> lock(gateMutex);
                hookEntered = true;
            }
            gateCv.notify_all();
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (std::chrono::steady_clock::now() < deadline) {
                if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) {
                    observedCancel.store(true, std::memory_order_relaxed);
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            {
                std::lock_guard<std::mutex> lock(gateMutex);
                hookExited = true;
            }
            gateCv.notify_all();
        });

    {
        Application app;
        app.createNewEditor("", tab1, "tab1", false);
        app.createNewEditor("", tab2, "tab2", false);
        ASSERT_EQ(app.getPendingLoadCount(), 2u);

        {
            std::unique_lock<std::mutex> lock(gateMutex);
            ASSERT_TRUE(gateCv.wait_for(lock, std::chrono::seconds(5), [&]() { return hookEntered; }));
        }

        // Request quit mid-load: must confirm immediately (no dirty editors) and cancel workers
        app.requestQuit();
        EXPECT_TRUE(app.isQuitConfirmed());
        // Destructor runs here: must save session including both pending tabs, then join cleanly!
    }

    {
        std::unique_lock<std::mutex> lock(gateMutex);
        ASSERT_TRUE(gateCv.wait_for(lock, std::chrono::seconds(5), [&]() { return hookExited; }));
    }
    GameDataCache::instance().setPreLoadHookForTesting(nullptr);
    EXPECT_TRUE(observedCancel.load());

    // Verify saved session did NOT drop the loading tabs!
    SessionManager::instance().load();
    const auto& saved = SessionManager::instance().getSessionState();
    ASSERT_EQ(saved.openProjectPaths.size(), 2u);
    EXPECT_EQ(fs::weakly_canonical(saved.openProjectPaths[0]), fs::weakly_canonical(tab1));
    EXPECT_EQ(fs::weakly_canonical(saved.openProjectPaths[1]), fs::weakly_canonical(tab2));
}

TEST_F(AsyncLoadTest, AsyncMigrationAnalyzeSupportsCancelAndReusesCachedPackOnApply) {
    // Build minimal v1 and v2 packs in tempRoot/packs
    const fs::path packsRoot = tempRoot / "packs";
    const fs::path v1Dir = packsRoot / "migtest" / "v1";
    const fs::path v2Dir = packsRoot / "migtest" / "v2";

    const std::string v1Json = R"({
        "schema_version": 4,
        "game": { "id": "migtest", "name": "MigTest", "data_version": "1.0" },
        "units": { "recipe_time": "s", "default_rate": "min" },
        "resource_kinds": { "item": { "label": "Item", "display_unit": "", "display_scale": 1 } },
        "resources": [
            { "id": "ore", "name": "Ore", "kind": "item" },
            { "id": "ingot", "name": "Ingot", "kind": "item" }
        ],
        "profiles": { "default": {} },
        "machines": [
            { "id": "smelter", "name": "Smelter", "profile": "default" }
        ],
        "recipes": [
            {
                "id": "smelt_v1",
                "name": "Smelt Ore",
                "time": 2.0,
                "machines": ["smelter"],
                "in": [{ "res": "ore", "amount": 2 }],
                "out": [{ "res": "ingot", "amount": 1 }]
            }
        ]
    })";

    const std::string v2Json = R"({
        "schema_version": 4,
        "game": { "id": "migtest", "name": "MigTest", "data_version": "2.0" },
        "units": { "recipe_time": "s", "default_rate": "min" },
        "resource_kinds": { "item": { "label": "Item", "display_unit": "", "display_scale": 1 } },
        "id_aliases": {
            "smelt_v1": "smelt_v2"
        },
        "resources": [
            { "id": "ore", "name": "Ore", "kind": "item" },
            { "id": "ingot", "name": "Ingot", "kind": "item" }
        ],
        "profiles": { "default": {} },
        "machines": [
            { "id": "smelter", "name": "Smelter", "profile": "default" }
        ],
        "recipes": [
            {
                "id": "smelt_v2",
                "name": "Smelt Ore v2",
                "time": 1.0,
                "machines": ["smelter"],
                "in": [{ "res": "ore", "amount": 2 }],
                "out": [{ "res": "ingot", "amount": 1 }]
            }
        ]
    })";

    ASSERT_TRUE(writeTextFile(v1Dir / "game.json", v1Json));
    ASSERT_TRUE(writeTextFile(v2Dir / "game.json", v2Json));

    AppSettings s = SettingsManager::instance().getSettings();
    s.gameDataPath = packsRoot;
    SettingsManager::instance().setSettings(s);
    SettingsManager::instance().save();

    Application app;
    const fs::path projPath = tempRoot / "mig_proj.fpp";
    app.createNewEditor(v1Dir / "game.json", projPath, "MigProj", false);
    app.waitForPendingLoads();
    ASSERT_EQ(app.getEditorCount(), 1u);

    FactoryNodeEditor* editor = app.getEditor(0);
    ASSERT_NE(editor, nullptr);
    editor->getGraph()->addNode("Smelt", "smelt_v1", "smelter");
    editor->save();

    openMigrateModal(app);
    drawFrame(app);

    // 1. Verify async migration analysis cancellation
    std::mutex gateMutex;
    std::condition_variable gateCv;
    bool hookEntered = false;
    bool hookExited = false;
    std::atomic<bool> observedCancel{false};
    GameDataCache::instance().setPreLoadHookForTesting(
        [&](const fs::path&, const std::atomic<bool>* cancelFlag) {
            {
                std::lock_guard<std::mutex> lock(gateMutex);
                hookEntered = true;
            }
            gateCv.notify_all();
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (std::chrono::steady_clock::now() < deadline) {
                if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) {
                    observedCancel.store(true, std::memory_order_relaxed);
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            {
                std::lock_guard<std::mutex> lock(gateMutex);
                hookExited = true;
            }
            gateCv.notify_all();
        });

    startMigrationAnalyze(app, editor, v2Dir / "game.json");
    EXPECT_TRUE(app.isMigrationAnalyzing());
    EXPECT_TRUE(app.hasActiveAnimations());

    {
        std::unique_lock<std::mutex> lock(gateMutex);
        ASSERT_TRUE(gateCv.wait_for(lock, std::chrono::seconds(5), [&]() { return hookEntered; }));
    }

    drawFrame(app);
    app.cancelMigrationAnalyze();
    EXPECT_FALSE(app.isMigrationAnalyzing());
    app.waitForMigrationAnalyze();
    {
        std::unique_lock<std::mutex> lock(gateMutex);
        ASSERT_TRUE(gateCv.wait_for(lock, std::chrono::seconds(5), [&]() { return hookExited; }));
    }
    EXPECT_TRUE(observedCancel.load());
    EXPECT_FALSE(hasMigratePreview(app));

    // 2. Run full async migration analysis to completion
    GameDataCache::instance().setPreLoadHookForTesting(nullptr);
    startMigrationAnalyze(app, editor, v2Dir / "game.json");
    app.waitForMigrationAnalyze();

    ASSERT_FALSE(app.isMigrationAnalyzing());
    ASSERT_TRUE(hasMigratePreview(app)) << "Migration analyze failed: " << getMigrateLoadError(app);

    std::shared_ptr<const LoadedPack> analyzedPack = getMigrateAnalyzedPack(app);
    ASSERT_NE(analyzedPack, nullptr);
    ASSERT_NE(analyzedPack->recipe_search_index, nullptr);
    const gamedata::RecipeSearchIndex* expectedIdxPtr = analyzedPack->recipe_search_index.get();

    // 3. Apply migration with the preloaded LoadedPack -> reuses cached RecipeSearchIndex directly
    MigrationResult preview = takeMigratePreviewResult(app);
    clearMigrateModalState(app);

    ASSERT_TRUE(app.migrateEditorInPlace(editor, std::move(preview), /*createBackupBeforeFirstSave=*/true,
                                         std::move(analyzedPack)));
    EXPECT_EQ(editor->getGraph()->getGameData().game.data_version, "2.0");
    EXPECT_EQ(editor->getRecipeSearchIndex().get(), expectedIdxPtr);
    ASSERT_EQ(editor->getGraph()->getNodes().size(), 1u);
    EXPECT_EQ(editor->getGraph()->getNodes().front().selected_recipe_key, "smelt_v2");
}

TEST_F(AsyncLoadTest, NewProjectDialogAndMigrateModalPreserveResidentPackCache) {
    const fs::path existingPath = tempRoot / "already_open.fpp";
    ASSERT_TRUE(saveMinimalSatisfactoryProject(existingPath));

    GameDataCache::instance().invalidateAll();
    GameDataCache::instance().resetStats();

    Application app;
    app.createNewEditor("", existingPath, "AlreadyOpen", false);
    app.waitForPendingLoads();
    ASSERT_EQ(app.getEditorCount(), 1u);
    EXPECT_EQ(GameDataCache::instance().residentCount(), 1u);
    EXPECT_EQ(GameDataCache::instance().stats().loads_started, 1u);
    EXPECT_EQ(GameDataCache::instance().stats().cache_hits, 0u);
    const uint64_t epochAfterFirstOpen = GameDataCache::instance().epoch();

    // Open New Project dialog (triggers IsWindowAppearing -> pack directory rescan)
    openNewProjectDialog(app);
    drawFrame(app);
    closeNewProjectDialog(app);

    // Open Migrate Pack modal (also refreshes pack list)
    openMigrateModal(app);
    drawFrame(app);
    clearMigrateModalState(app);

    // Neither dialog should have invalidated the resident GameDataCache!
    EXPECT_EQ(GameDataCache::instance().epoch(), epochAfterFirstOpen);
    EXPECT_EQ(GameDataCache::instance().residentCount(), 1u);

    // Creating a new project with the already-open pack MUST be an instant cache hit (no reload)
    const fs::path newProjPath = tempRoot / "second_project.fpp";
    app.createNewEditor(satisfactoryTestManifest(), newProjPath, "SecondProject", false);
    app.waitForPendingLoads();
    ASSERT_EQ(app.getEditorCount(), 2u);

    const auto stats = GameDataCache::instance().stats();
    EXPECT_EQ(stats.loads_started, 1u);
    EXPECT_EQ(stats.cache_hits, 1u);
    EXPECT_EQ(app.getEditor(0)->getRecipeSearchIndex().get(),
              app.getEditor(1)->getRecipeSearchIndex().get());
}
