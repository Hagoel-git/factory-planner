//
// Created by hagoel on 8/17/25.
//

#ifndef PROJECTIO_H
#define PROJECTIO_H


#include <filesystem>
#include <string>
#include "imgui-node-editor/imgui_node_editor.h"

class FactoryGraph;
struct SubgraphCamera;

class ProjectIO {
public:
    static constexpr int kFormatVersion = 2;

    static bool saveProject(const std::filesystem::path &path, const FactoryGraph &factoryGraph,
                            ax::NodeEditor::EditorContext* context = nullptr,
                            const SubgraphCamera* rootCameraOverride = nullptr);
    static bool loadProject(const std::filesystem::path &path, FactoryGraph &factoryGraph,
                            std::string* outError = nullptr,
                            SubgraphCamera* outRootCamera = nullptr);

};



#endif //PROJECTIO_H
