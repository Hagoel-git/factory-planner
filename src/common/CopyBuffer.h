#ifndef COPYBUFFER_H
#define COPYBUFFER_H

#include <unordered_map>
#include <unordered_set>
#include <filesystem>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "core/graph/Node.h"
#include "core/graph/Port.h"
#include "core/graph/Connection.h"
#include "core/graph/Subgraph.h"

class FactoryNodeEditor;

struct CopyBuffer {
    std::unordered_map<uint64_t, Node> nodes;       // id->Node; copies of Node (value-copied, includes Node::position)
    std::unordered_map<uint64_t, Port> ports;       // id->Port copies of Port (value-copied) for quick lookup
    std::unordered_set<Connection> connections;     // copies of Connection that touch selected nodes/subgraphs

    // Recursive subgraph hierarchy clipboard data (Subgraphs spec §6.4)
    std::unordered_map<uint64_t, Subgraph> subgraphs;
    std::unordered_set<uint64_t> rootCopiedSubgraphIds;
    std::unordered_set<uint64_t> rootCopiedNodeIds;
    std::vector<std::pair<CrossingWaypointKey, CrossingWaypointData>> crossingWaypoints;

    std::string gameId;
    std::string gameName;
    const FactoryNodeEditor* sourceEditor = nullptr;

    bool isEmpty() const {
        return nodes.empty() && subgraphs.empty();
    }

    void clear() {
        nodes.clear();
        ports.clear();
        connections.clear();
        subgraphs.clear();
        rootCopiedSubgraphIds.clear();
        rootCopiedNodeIds.clear();
        crossingWaypoints.clear();
        gameId.clear();
        gameName.clear();
        sourceEditor = nullptr;
    }

};
#endif //COPYBUFFER_H