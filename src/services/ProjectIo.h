//
// Created by hagoel on 8/17/25.
//

#ifndef PROJECTIO_H
#define PROJECTIO_H


#include <filesystem>
#include <memory>
#include <string>
#include <vector>
#include <nlohmann/json.hpp>
#include "imgui-node-editor/imgui_node_editor.h"
#include "core/graph/FactoryGraph.h"
#include "core/graph/Subgraph.h"
#include "services/GameDataCache.h"

struct ProjectLoadHeader {
    std::string game_id;
    std::string data_version;
    nlohmann::json project_json; // Parsed root JSON (format_version already validated)
};

struct ProjectLoadResult {
    bool ok = false;
    bool cancelled = false;
    std::string error;
    std::vector<std::string> warnings;
    std::shared_ptr<const LoadedPack> pack;
    std::unique_ptr<FactoryGraph> graph;
    SubgraphCamera root_camera;
};

class ProjectIO {
public:
    static constexpr int kFormatVersion = 2;

    static bool saveProject(const std::filesystem::path &path, const FactoryGraph &factoryGraph,
                            ax::NodeEditor::EditorContext* context = nullptr,
                            const SubgraphCamera* rootCameraOverride = nullptr);
    static bool loadProject(const std::filesystem::path &path, FactoryGraph &factoryGraph,
                            std::string* outError = nullptr,
                            SubgraphCamera* outRootCamera = nullptr);

    // Side-effect-free (worker-thread safe) loading pipeline helpers (notifications-and-async-load.md §3.3):
    // Never calls NotificationManager or ax::NodeEditor.
    static bool readAndValidateProjectHeader(
        const std::filesystem::path& path,
        ProjectLoadHeader& outHeader,
        std::string& outError);

    static std::filesystem::path resolvePackageManifestForProject(
        const std::string& gameId,
        const std::string& dataVersion,
        const std::filesystem::path& gameDataRoot);

    static bool deserializeProjectFromHeader(
        const ProjectLoadHeader& header,
        std::shared_ptr<const LoadedPack> pack,
        ProjectLoadResult& outResult);
};



#endif //PROJECTIO_H
