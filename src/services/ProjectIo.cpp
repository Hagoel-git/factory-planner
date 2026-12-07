#include "ProjectIo.h"
#include <cmath>
#include <cstdint>
#include <fstream>
#include <absl/log/log.h>

#include <imgui-node-editor/imgui_node_editor.h>

#include "NotificationManager.h"
#include "common/FilesystemUtils.h"
#include "core/graph/FactoryGraph.h"
#include "core/data/GameDataManager.h"
#include "core/data/GameDataScanner.h"
#include "services/SettingsManager.h"
#include <nlohmann/json.hpp>

using json = nlohmann::json;
namespace ed = ax::NodeEditor;

namespace {

bool failProjectLoad(const std::string& logMsg, const std::string& userMsg, std::string* outError) {
    if (!logMsg.empty()) {
        LOG(ERROR) << logMsg;
    }
    NotificationManager::instance().addNotification(
        "Error Loading Project",
        userMsg,
        NotificationType::Error);
    if (outError) {
        *outError = userMsg;
    }
    return false;
}

bool validateProjectFormatVersion(const json& projectData, const std::filesystem::path& path, std::string* outError) {
    if (!projectData.contains("format_version")) {
        return failProjectLoad(
            "Project file is missing required 'format_version': " + pathToUtf8(path),
            "Unsupported project file: missing 'format_version' (this build supports version " +
                std::to_string(ProjectIO::kFormatVersion) + ").",
            outError);
    }

    const json& verJson = projectData["format_version"];
    if (!verJson.is_number_integer()) {
        std::string gotDesc = verJson.is_number_float()
            ? ("non-integer number " + verJson.dump())
            : std::string(verJson.type_name());
        return failProjectLoad(
            "Invalid project 'format_version' in " + pathToUtf8(path) + ": expected integer " +
                std::to_string(ProjectIO::kFormatVersion) + ", got " + gotDesc,
            "Invalid project format version: expected integer " +
                std::to_string(ProjectIO::kFormatVersion) + ", got " + gotDesc + ".",
            outError);
    }

    constexpr auto kExpected = static_cast<uint64_t>(ProjectIO::kFormatVersion);
    if (verJson.is_number_unsigned()) {
        const uint64_t version = verJson.get<uint64_t>();
        if (version > kExpected) {
            return failProjectLoad(
                "Unsupported newer project format_version " + std::to_string(version) +
                    " in " + pathToUtf8(path) + " (supported: " + std::to_string(ProjectIO::kFormatVersion) + ")",
                "Unsupported project format version " + std::to_string(version) +
                    " (newer than supported version " + std::to_string(ProjectIO::kFormatVersion) +
                    "). Please update Factory Planner.",
                outError);
        }
        if (version < kExpected) {
            return failProjectLoad(
                "Unsupported project format_version " + std::to_string(version) +
                    " in " + pathToUtf8(path) + " (supported: " + std::to_string(ProjectIO::kFormatVersion) + ")",
                "Unsupported project format version " + std::to_string(version) +
                    " (this build supports version " + std::to_string(ProjectIO::kFormatVersion) + ").",
                outError);
        }
    } else {
        const int64_t version = verJson.get<int64_t>();
        if (version != static_cast<int64_t>(ProjectIO::kFormatVersion)) {
            return failProjectLoad(
                "Unsupported project format_version " + std::to_string(version) +
                    " in " + pathToUtf8(path) + " (supported: " + std::to_string(ProjectIO::kFormatVersion) + ")",
                "Unsupported project format version " + std::to_string(version) +
                    " (this build supports version " + std::to_string(ProjectIO::kFormatVersion) + ").",
                outError);
        }
    }

    return true;
}

} // namespace

bool ProjectIO::saveProject(const std::filesystem::path &path, const FactoryGraph &factoryGraph,
                            ax::NodeEditor::EditorContext *context,
                            const SubgraphCamera* rootCameraOverride) {
    ed::EditorContext* prevEditor = ed::GetCurrentEditor();
    try {
        json projectData;
        projectData["format_version"] = kFormatVersion;

        // Serialize Root camera view state directly via nlohmann::json (Subgraphs spec §9.1, S16)
        ImVec2 scroll(0.0f, 0.0f);
        float zoom = 1.0f;
        if (rootCameraOverride != nullptr && rootCameraOverride->initialized) {
            if (rootCameraOverride->scroll.isFinite()) {
                scroll = ImVec2(rootCameraOverride->scroll.x, rootCameraOverride->scroll.y);
            }
            if (std::isfinite(rootCameraOverride->zoom) && rootCameraOverride->zoom > 0.0f) {
                zoom = rootCameraOverride->zoom;
            }
            VLOG(2) << "Root camera override view state serialized.";
        } else if (context != nullptr) {
            ed::SetCurrentEditor(context);
            ed::GetViewState(&scroll, &zoom);
            ed::SetCurrentEditor(prevEditor);
            if (!std::isfinite(scroll.x) || !std::isfinite(scroll.y)) {
                scroll = ImVec2(0.0f, 0.0f);
            }
            if (!std::isfinite(zoom) || zoom <= 0.0f) {
                zoom = 1.0f;
            }
            VLOG(2) << "Camera view state serialized.";
        }
        projectData["camera"] = {
            {"scroll", json::array({scroll.x, scroll.y})},
            {"zoom", zoom}
        };

        // Serialize graph data
        projectData["graph_data"] = factoryGraph.serialize();
        VLOG(2) << "Graph data serialized.";

        // Add metadata
        projectData["timestamp"] = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();

        // Write atomically with better error handling
        std::filesystem::path tmp = path;
        tmp += ".tmp";
        {
            std::ofstream ofs(tmp, std::ios::binary);
            if (!ofs) {
                LOG(ERROR) << "Failed to create temporary file: " << tmp;
                NotificationManager::instance().addNotification(
                    "Error Saving Project",
                    "Failed to create temporary file for saving project.",
                    NotificationType::Error);
                return false;
            }

            std::string jsonStr = projectData.dump(2); // Pretty print with 2-space indent
            ofs << jsonStr;
            ofs.flush();

            if (!ofs.good()) {
                LOG(ERROR) << "Failed to write data to temporary file: " << tmp;
                NotificationManager::instance().addNotification(
                    "Error Saving Project",
                    "Failed to write project data to temporary file.",
                    NotificationType::Error);
                ofs.close();
                std::error_code ec;
                std::filesystem::remove(tmp, ec); // Clean up temp file
                return false;
            }
            ofs.close();
            if (!ofs.good()) {
                LOG(ERROR) << "Failed to close temporary file: " << tmp;
                NotificationManager::instance().addNotification(
                    "Error Saving Project",
                    "Failed to finalize project data writing.",
                    NotificationType::Error);
                std::error_code ec;
                std::filesystem::remove(tmp, ec);
                return false;
            }
        }

        VLOG(2) << "Project data written to temporary file.";

        // Atomic rename
        std::error_code ec;
        std::filesystem::rename(tmp, path, ec);
        VLOG(2) << "Temporary file renamed to final path.";
        if (ec) {
            LOG(ERROR) << "Failed to rename temp file to final path: " << ec.message();
            NotificationManager::instance().addNotification(
                "Error Saving Project",
                "Failed to finalize project save operation.",
                NotificationType::Error);
            std::error_code rmEc;
            std::filesystem::remove(tmp, rmEc); // Clean up temp file
            return false;
        }
        NotificationManager::instance().addNotification(
            "Project Saved",
            "Project saved successfully",
            NotificationType::Info,
            3.0f);
        return true;

    } catch (const std::exception& e) {
        LOG(ERROR) << "Exception during save: " << e.what();
        NotificationManager::instance().addNotification(
            "Error Saving Project",
            "An error occurred while saving the project: " + std::string(e.what()),
            NotificationType::Error);
        ed::SetCurrentEditor(prevEditor);
        return false;
    }
}

bool ProjectIO::loadProject(const std::filesystem::path &path, FactoryGraph &factoryGraph,
                            std::string* outError, SubgraphCamera* outRootCamera) {
    if (outError) {
        outError->clear();
    }
    if (outRootCamera) {
        *outRootCamera = SubgraphCamera{};
    }

    try {
        // Check if file exists
        if (!std::filesystem::exists(path)) {
            return failProjectLoad(
                "Project file does not exist: " + pathToUtf8(path),
                "Project file does not exist: " + pathToUtf8(path),
                outError);
        }

        std::ifstream ifs(path);
        if (!ifs) {
            return failProjectLoad(
                "Failed to open project file: " + pathToUtf8(path),
                "Failed to open project file: " + pathToUtf8(path),
                outError);
        }

        json projectData;
        try {
            ifs >> projectData;
        } catch (const json::parse_error& e) {
            return failProjectLoad(
                "Failed to parse project file: " + std::string(e.what()),
                "Failed to parse project file: " + std::string(e.what()),
                outError);
        }

        VLOG(2) << "Project file parsed successfully.";

        if (!projectData.is_object()) {
            return failProjectLoad(
                "Invalid project file format: root is not an object.",
                "Invalid project file format.",
                outError);
        }

        if (!validateProjectFormatVersion(projectData, path, outError)) {
            return false;
        }

        // Load graph data first
        if (!projectData.contains("graph_data") || !projectData["graph_data"].is_object()) {
            return failProjectLoad(
                "Project file does not contain valid graph_data: " + pathToUtf8(path),
                "Project file does not contain valid graph data: " + pathToUtf8(path),
                outError);
        }

        try {
            const auto& graphDataJson = projectData["graph_data"];
            std::string targetGameId;
            std::string targetVersion;
            if (graphDataJson.contains("game") && graphDataJson["game"].is_object()) {
                targetGameId = graphDataJson["game"].value("id", "");
                targetVersion = graphDataJson["game"].value("data_version", "");
            }

            if (factoryGraph.getGameData().game.id.empty() && factoryGraph.getGameData().recipes.empty()) {
                GameDataManager game_data_manager;
                std::string error;
                std::vector<GameDataPackage> packages =
                    scanForGameData(SettingsManager::instance().getSettings().gameDataPath);
                std::filesystem::path gameDataPath;
                std::error_code ec;

                auto resolvePkgPath = [&](const GameDataPackage& pkg) {
                    if (pkg.dataFilePath.is_absolute() || (std::filesystem::exists(pkg.dataFilePath, ec) && !ec)) {
                        return pkg.dataFilePath;
                    }
                    return SettingsManager::instance().getSettings().gameDataPath / pkg.dataFilePath;
                };

                // Prefer exact (game.id, data_version) match first, then fallback to matching game.id
                for (const auto& pkg : packages) {
                    if (!targetGameId.empty() && pkg.uuid == targetGameId &&
                        !targetVersion.empty() && pkg.dataVersion == targetVersion) {
                        gameDataPath = resolvePkgPath(pkg);
                        break;
                    }
                }
                if (gameDataPath.empty()) {
                    for (const auto& pkg : packages) {
                        if (!targetGameId.empty() && pkg.uuid == targetGameId) {
                            gameDataPath = resolvePkgPath(pkg);
                            break;
                        }
                    }
                }

                if (gameDataPath.empty()) {
                    return failProjectLoad(
                        "Game data package not found for project: " + pathToUtf8(path) +
                            " (game.id: " + targetGameId + ")",
                        "Game data package not found for project: " + pathToUtf8(path) +
                            " (game.id: " + targetGameId + ")",
                        outError);
                }
                if (!game_data_manager.loadFromFile(gameDataPath, error)) {
                    return failProjectLoad(
                        "Failed to load game data from file: " + error,
                        "Failed to load game data from file: " + error,
                        outError);
                }

                if (!factoryGraph.deserialize(graphDataJson, game_data_manager.currentShared())) {
                    const std::string errMsg = factoryGraph.getLastLoadError().empty()
                        ? "Failed to deserialize graph data."
                        : factoryGraph.getLastLoadError();
                    return failProjectLoad("", errMsg, outError);
                }
            } else {
                if (!factoryGraph.deserialize(graphDataJson, factoryGraph.getGameDataShared())) {
                    const std::string errMsg = factoryGraph.getLastLoadError().empty()
                        ? "Failed to deserialize graph data."
                        : factoryGraph.getLastLoadError();
                    return failProjectLoad("", errMsg, outError);
                }
            }

            for (const auto& warn : factoryGraph.getLoadWarnings()) {
                NotificationManager::instance().addNotification(
                    "Project Load Warning",
                    warn,
                    NotificationType::Warning);
            }
        } catch (const std::exception& e) {
            return failProjectLoad(
                "Failed to deserialize graph data: " + std::string(e.what()),
                "Failed to deserialize graph data: " + std::string(e.what()),
                outError);
        }
        VLOG(2) << "Graph data deserialized successfully.";

        // Parse Root camera view state if present; expose to caller and apply to editor context when active
        if (projectData.contains("camera") && projectData["camera"].is_object()) {
            const auto& camJson = projectData["camera"];
            ImVec2 scroll(0.0f, 0.0f);
            float zoom = 1.0f;
            if (camJson.contains("scroll") && camJson["scroll"].is_array() && camJson["scroll"].size() >= 2 &&
                camJson["scroll"][0].is_number() && camJson["scroll"][1].is_number()) {
                const float sx = camJson["scroll"][0].get<float>();
                const float sy = camJson["scroll"][1].get<float>();
                if (std::isfinite(sx) && std::isfinite(sy)) {
                    scroll = ImVec2(sx, sy);
                }
            }
            if (camJson.contains("zoom") && camJson["zoom"].is_number()) {
                const float z = camJson["zoom"].get<float>();
                if (std::isfinite(z) && z > 0.0f) {
                    zoom = z;
                }
            }
            if (outRootCamera) {
                outRootCamera->scroll = Vec2{scroll.x, scroll.y};
                outRootCamera->zoom = zoom;
                outRootCamera->initialized = true;
            }
            if (ed::GetCurrentEditor() != nullptr) {
                ed::SetViewState(scroll, zoom);
                VLOG(2) << "Camera view state applied successfully.";
            }
        }
        return true;

    } catch (const std::exception& e) {
        return failProjectLoad(
            "Exception during load: " + std::string(e.what()),
            "An error occurred while loading the project: " + std::string(e.what()),
            outError);
    }
}