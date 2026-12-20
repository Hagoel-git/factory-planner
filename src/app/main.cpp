#include "imgui.h"
#include "backends/imgui_impl_glfw.h"
#include "backends/imgui_impl_opengl3.h"
#include "imgui_node_editor.h"
#include <GLFW/glfw3.h>
#include <nfd.h>
#include <thread>

#include "nfd_glfw3.h"
#include "app/Application.h"
#include "editor/Theme.h"
#include "services/NotificationManager.h"
#include "services/SettingsManager.h"
#include "common/FramePacer.h"

#include "absl/log/log.h"
#include "absl/log/initialize.h"
#include "absl/flags/flag.h"
#include "absl/flags/parse.h"
#include "absl/log/globals.h"
#include "absl/log/log_sink_registry.h"
#include "absl/debugging/failure_signal_handler.h"
#include "absl/debugging/symbolize.h"
#include <fstream>
#include <cstdio>
#include <iostream>
#include <filesystem>
#include <string>

// [CONSTANTS] extract magic numbers for configuration
constexpr double IDLE_THRESHOLD_SECONDS = 0.5;    // Time before dropping to idle mode
constexpr double IDLE_POLL_TIMEOUT_SECONDS = 0.1; // Wait time when idle

ABSL_FLAG(std::string, game_data_dir, "",
          "Override the game data packs directory for this session (e.g. a local factory-planner-packs/packs checkout).");

// Return true if current session *looks like* Wayland.
static bool runningOnWayland()
{
    const char *xdg = std::getenv("XDG_SESSION_TYPE");
    if (xdg && std::strcmp(xdg, "wayland") == 0) return true;

    // Some setups set WAYLAND_DISPLAY (useful for Wayland sessions or XWayland clients)
    if (std::getenv("WAYLAND_DISPLAY")) return true;

    return false;
}

static void glfw_error_callback(int error, const char *description) {
    LOG(ERROR) << "GLFW Error " << error << ": " << description;
}

void redirectStdErrToLogFile(const std::string& log_path) {
    FILE* new_stream;

#ifdef _WIN32
    errno_t err = freopen_s(&new_stream, log_path.c_str(), "w", stderr);
    if (err != 0) {
        std::cerr << "Failed to redirect stderr to log file: " << log_path << std::endl;
    }
#else
    new_stream = freopen(log_path.c_str(), "w", stderr);
    if (new_stream == nullptr) {
        std::cerr << "Failed to redirect stderr to log file: " << log_path << std::endl;
    }
#endif

    // Disable buffering so logs appear in the file immediately
    if (stderr) {
        setvbuf(stderr, nullptr, _IONBF, 0);
    }
}

static bool checkUserInteraction() {
    ImGuiIO& io = ImGui::GetIO();

    // Check Mouse/Scroll
    if (ImGui::IsAnyMouseDown() || io.MouseWheel != 0.0f || io.MouseDelta.x != 0.0f || io.MouseDelta.y != 0.0f) {
        return true;
    }

    // Check Keyboard
    for (int key = ImGuiKey_NamedKey_BEGIN; key < ImGuiKey_NamedKey_END; key++) {
        if (ImGui::IsKeyDown((ImGuiKey)key)) {
            return true;
        }
    }

    return false;
}

int main(int argc, char **argv) {
    absl::InitializeSymbolizer(argv[0]);
    absl::InitializeLog();
    absl::SetGlobalVLogLevel(2);
    absl::SetStderrThreshold(absl::LogSeverityAtLeast::kInfo);

    const std::string latest_log_name = "factory_planner.log";
    const std::string prev_log_name = "factory_planner.previous.log";
    const std::filesystem::path latest_log_path = getExecutableDirectory().value_or(std::filesystem::current_path()) / latest_log_name;
    const std::filesystem::path prev_log_path = getExecutableDirectory().value_or(std::filesystem::current_path()) / prev_log_name;

    try {
        if (std::filesystem::exists(prev_log_path)) {
            std::filesystem::remove(prev_log_path);
        }
        std::filesystem::rename(latest_log_path, prev_log_path);
    } catch (const std::filesystem::filesystem_error& e) {
        std::cerr << "Failed to rotate log file: " << e.what() << std::endl;
    }

    redirectStdErrToLogFile(latest_log_path.string());
    absl::FailureSignalHandlerOptions handler_options;
    absl::InstallFailureSignalHandler(handler_options);

    absl::ParseCommandLine(argc, argv);
    LOG(INFO) << "Starting Factory Planner Application";

    SettingsManager::instance().load();
    const std::string gameDataDirFlag = absl::GetFlag(FLAGS_game_data_dir);
    if (!gameDataDirFlag.empty()) {
        std::filesystem::path overridePath = pathFromUtf8(gameDataDirFlag);
        std::error_code ec;
        const std::filesystem::path canonical = std::filesystem::weakly_canonical(overridePath, ec);
        if (!ec && !canonical.empty()) {
            overridePath = canonical;
        }
        LOG(INFO) << "Using --game_data_dir override: " << pathToUtf8(overridePath);
        SettingsManager::instance().setGameDataPathOverride(overridePath);
    }
    const auto& settings = SettingsManager::instance().getSettings();
    int initWidth = settings.windowWidth;
    int initHeight = settings.windowHeight;
    bool initMaximized = settings.windowMaximized;

    // Setup window
    glfwSetErrorCallback(glfw_error_callback);
    if (!glfwInit()) {
        LOG(FATAL) << "Failed to initialize GLFW";
        return 1;
    }
    LOG(INFO) << "GLFW initialized successfully";
    // GL 3.2 + GLSL 150
    const char *glsl_version = "#version 150";
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 2);
    glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
#ifdef __APPLE__
    glfwWindowHint(GLFW_OPENGL_FORWARD_COMPAT, GL_TRUE);
#endif

    if (initMaximized) {
        glfwWindowHint(GLFW_MAXIMIZED, GLFW_TRUE);
    }

    GLFWwindow *window = glfwCreateWindow(initWidth, initHeight, "Factory Planner", nullptr, nullptr);
    if (window == nullptr) {
        LOG(FATAL) << "Failed to create GLFW window";
        return 1;
    }

    VLOG(2) << "Window created";

    glfwMakeContextCurrent(window);

    LOG(INFO) << "OpenGL Info:";
    LOG(INFO) << "  Vendor: " << glGetString(GL_VENDOR);
    LOG(INFO) << "  Renderer: " << glGetString(GL_RENDERER);
    LOG(INFO) << "  Version: " << glGetString(GL_VERSION);

#if __linux__
    bool is_wayland = runningOnWayland();

    LOG(INFO) << "Running on " << (is_wayland ? "Wayland" : "X11");
    if (is_wayland) {
        // disable EGL-level vsync so we won't block inside glfwSwapBuffers()
        glfwSwapInterval(0);
    } else {
        glfwSwapInterval(1);
    }

    // workaround for wayland: match native display refresh rate if available, defaulting to 60.0 FPS
    double targetFps = 60.0;
    GLFWmonitor* primaryMonitor = glfwGetPrimaryMonitor();
    if (primaryMonitor) {
        const GLFWvidmode* mode = glfwGetVideoMode(primaryMonitor);
        if (mode && mode->refreshRate > 0) {
            targetFps = static_cast<double>(mode->refreshRate);
            LOG(INFO) << "Wayland primary monitor refresh rate detected: " << targetFps << " Hz";
        }
    }
    common::FramePacer framePacer(targetFps);
#endif


    if (NFD_Init() != NFD_OKAY) {
        LOG(FATAL) << "Failed to initialize Native File Dialog";
        return 1;
    }

    // Setup Dear ImGui context
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO &io = ImGui::GetIO();
    (void) io;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
    static const std::string iniFilePath = (getExecutableDirectory().value_or(std::filesystem::current_path()) / "docking_layout.ini").string();
    io.IniFilename = iniFilePath.c_str();
    io.LogFilename = nullptr;

    // Setup Dear ImGui style (VS Code Dark+ / Light+ palette)
    theme::applyImGuiTheme(theme::getThemePalette(settings.themeName), 1.0f, settings.fontSize);

    LOG(INFO) << "ImGui context created";

    // Setup Platform/Renderer backends
    ImGui_ImplGlfw_InitForOpenGL(window, true);
    ImGui_ImplOpenGL3_Init(glsl_version);

    LOG(INFO) << "ImGui backends initialized";
    {
        Application app;

        // Wake idle glfwWaitEventsTimeout immediately when background tasks or notifications update
        NotificationManager::instance().setWakeupCallback([]() {
            glfwPostEmptyEvent();
        });

        // Wire HiDPI monitor content scaling (§7.2). ImGui_ImplGlfw_GetContentScaleForWindow uses
        // glfwGetWindowContentScale on X11/Windows and returns 1.0 on Wayland/macOS where
        // DisplayFramebufferScale already provides crisp HiDPI rasterization without double scaling.
        const float initialDpiScale = ImGui_ImplGlfw_GetContentScaleForWindow(window);
        app.setDpiScale(initialDpiScale);
        glfwSetWindowUserPointer(window, &app);
        glfwSetWindowContentScaleCallback(window, [](GLFWwindow* w, float /*xscale*/, float /*yscale*/) {
            if (auto* appPtr = static_cast<Application*>(glfwGetWindowUserPointer(w))) {
                const float nextScale = ImGui_ImplGlfw_GetContentScaleForWindow(w);
                LOG(INFO) << "Window content scale changed: " << nextScale;
                appPtr->setDpiScale(nextScale);
            }
        });

        double lastActivityTime = glfwGetTime();
#if __linux__
        if (is_wayland) {
            framePacer.reset();
        }
#endif
        // Main loop
        while (!app.isQuitConfirmed()) {
            if (glfwWindowShouldClose(window)) {
                glfwSetWindowShouldClose(window, GLFW_FALSE); // Cancel immediate closure
                app.requestQuit(); // Start the unsaved changes workflow
                if (app.isQuitConfirmed()) break;
            }

            bool isIconified = (glfwGetWindowAttrib(window, GLFW_ICONIFIED) != 0);
            double currentTime = glfwGetTime();
            bool hasAnimations = !isIconified && app.hasActiveAnimations();
            bool wasIdle = common::FramePacer::shouldBeIdle(isIconified, hasAnimations, currentTime, lastActivityTime, IDLE_THRESHOLD_SECONDS);
            bool isIdle = wasIdle;

            if (!isIdle) {
                glfwPollEvents();
            } else {
                glfwWaitEventsTimeout(IDLE_POLL_TIMEOUT_SECONDS);
            }

            // Start the Dear ImGui frame
            ImGui_ImplOpenGL3_NewFrame();
            ImGui_ImplGlfw_NewFrame();
            ImGui::NewFrame();

            // Update Idle Status if interaction detected
            if (!isIconified && checkUserInteraction()) {
                lastActivityTime = glfwGetTime();
                isIdle = false;
            }

            // Draw the application
            app.draw();

            // Keep awake if animations are running (flow animation, fit view, toast notifications)
            if (!isIconified && app.hasActiveAnimations()) {
                isIdle = false;
            }

#if __linux__
            // Wayland Fix: Reset timer if we just woke up from idle
            if (is_wayland && wasIdle && !isIdle) {
                framePacer.reset();
            }
#endif

            // Rendering
            ImGui::Render();
            int display_w, display_h;
            glfwGetFramebufferSize(window, &display_w, &display_h);
            glViewport(0, 0, display_w, display_h);
            const ImVec4 clearCol = theme::getActiveThemePalette().canvasBg;
            glClearColor(clearCol.x, clearCol.y, clearCol.z, 1.0f);
            glClear(GL_COLOR_BUFFER_BIT);
            ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());

#if __linux__
            // fix for Wayland: Application not responding with vsync enabled, so we use a manual frame rate control
            if (is_wayland) {
                if (!isIdle) {
                    framePacer.pace();
                } else {
                    double frameElapsed = glfwGetTime() - currentTime;
                    double remainingSleep = common::FramePacer::calculateRemainingIdleSleep(frameElapsed, IDLE_POLL_TIMEOUT_SECONDS);
                    if (remainingSleep > 0.0) {
                        std::this_thread::sleep_for(std::chrono::duration<double>(remainingSleep));
                    }
                    framePacer.reset();
                }
            }
#endif

            glfwSwapBuffers(window);
        }

        LOG(INFO) << "Shutting down application";

        AppSettings newSettings = SettingsManager::instance().getSettings();

        int maximized = glfwGetWindowAttrib(window, GLFW_MAXIMIZED);
        newSettings.windowMaximized = (maximized == GLFW_TRUE);

        if (!newSettings.windowMaximized) {
            int w, h;
            glfwGetWindowSize(window, &w, &h);
            newSettings.windowWidth = w;
            newSettings.windowHeight = h;
        }

        SettingsManager::instance().setSettings(newSettings);
        NotificationManager::instance().setWakeupCallback(nullptr);
        glfwSetWindowContentScaleCallback(window, nullptr);
        glfwSetWindowUserPointer(window, nullptr);
        // Application destructor will run here and call SettingsManager::save()
    }
    // Cleanup
    ImGui_ImplOpenGL3_Shutdown();
    ImGui_ImplGlfw_Shutdown();
    ImGui::DestroyContext();

    NFD_Quit();
    glfwDestroyWindow(window);
    glfwTerminate();

    LOG(INFO) << "Shutdown complete";

    return 0;
}