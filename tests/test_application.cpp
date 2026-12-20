#include "ApplicationTestFixture.h"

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












