#include "FactoryGraph.h"
#include "core/data/GameDataManager.h"
#include "core/graph/NodeLayout.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <queue>
#include <unordered_set>
#include <utility>
#include <absl/log/log.h>

namespace {

std::optional<uint64_t> parseNonNegativeUint64(const nlohmann::json& val) {
    if (val.is_number_unsigned()) {
        return val.get<uint64_t>();
    }
    if (val.is_number_integer()) {
        const int64_t signedVal = val.get<int64_t>();
        if (signedVal >= 0) {
            return static_cast<uint64_t>(signedVal);
        }
    }
    return std::nullopt;
}

std::optional<uint64_t> parseStrictUint64Key(const std::string& key) {
    if (key.empty() || key[0] < '0' || key[0] > '9') {
        return std::nullopt;
    }
    uint64_t value = 0;
    const char* begin = key.data();
    const char* end = begin + key.size();
    const auto [ptr, ec] = std::from_chars(begin, end, value);
    if (ec != std::errc{} || ptr != end) {
        return std::nullopt;
    }
    return value;
}

CrossingWaypointData sanitizeCrossingWaypointData(CrossingWaypointData data) {
    std::vector<Vec2> sanitized;
    sanitized.reserve(data.waypoints.size());
    std::optional<size_t> remappedLabel;
    for (size_t i = 0; i < data.waypoints.size(); ++i) {
        if (data.waypoints[i].isFinite()) {
            if (data.label_waypoint_index.has_value() && *data.label_waypoint_index == i) {
                remappedLabel = sanitized.size();
            }
            sanitized.push_back(data.waypoints[i]);
        }
    }
    data.waypoints = std::move(sanitized);
    data.label_waypoint_index = remappedLabel;
    return data;
}

nlohmann::json serializeVisualEndpointKey(const VisualEndpointKey& ep, bool defaultIsOutput) {
    nlohmann::json out = nlohmann::json::object();
    out["kind"] = visualEndpointKindToString(ep.kind);
    out["id"] = ep.id;
    if (ep.kind == VisualEndpointKind::SubgraphProxyPin) {
        out["resource"] = ep.resource_key;
        out["output"] = ep.is_output;
    } else if (ep.is_output != defaultIsOutput) {
        out["output"] = ep.is_output;
    }
    return out;
}

std::optional<VisualEndpointKey> deserializeVisualEndpointKey(
    const nlohmann::json& epJson,
    bool defaultIsOutput,
    const GameData& gameData) {
    if (!epJson.is_object()) {
        return std::nullopt;
    }
    if (!epJson.contains("kind") || !epJson["kind"].is_string()) {
        return std::nullopt;
    }
    const auto kind = visualEndpointKindFromString(epJson["kind"].get<std::string>());
    if (!kind.has_value()) {
        return std::nullopt;
    }
    if (!epJson.contains("id")) {
        return std::nullopt;
    }
    const auto id = parseNonNegativeUint64(epJson["id"]);
    if (!id.has_value()) {
        return std::nullopt;
    }

    VisualEndpointKey ep;
    ep.kind = *kind;
    ep.id = *id;
    ep.is_output = (epJson.contains("output") && epJson["output"].is_boolean())
        ? epJson["output"].get<bool>()
        : defaultIsOutput;

    if (ep.kind == VisualEndpointKind::SubgraphProxyPin) {
        if (!epJson.contains("resource") || !epJson["resource"].is_string()) {
            return std::nullopt;
        }
        const std::string rawRes = epJson["resource"].get<std::string>();
        const std::string resolvedRes = rawRes.empty() ? std::string{} : gameData.resolveResourceId(rawRes);
        ep.resource_key = resolvedRes.empty() ? rawRes : resolvedRes;
    }
    return ep;
}

bool visualEndpointLess(const VisualEndpointKey& a, const VisualEndpointKey& b) {
    if (a.kind != b.kind) return static_cast<uint8_t>(a.kind) < static_cast<uint8_t>(b.kind);
    if (a.id != b.id) return a.id < b.id;
    if (a.resource_key != b.resource_key) return a.resource_key < b.resource_key;
    return a.is_output < b.is_output;
}

bool crossingWaypointKeyLess(const CrossingWaypointKey& a, const CrossingWaypointKey& b) {
    if (a.canvas_subgraph_id != b.canvas_subgraph_id) {
        return a.canvas_subgraph_id < b.canvas_subgraph_id;
    }
    if (a.from != b.from) return visualEndpointLess(a.from, b.from);
    return visualEndpointLess(a.to, b.to);
}

} // namespace

uint64_t FactoryGraph::addNode(const std::string& name, std::string recipe_key, std::string machine_key) {
    uint64_t id = m_nextNodeId++;
    size_t index = m_nodes.size();
    m_nodes.emplace_back(name, id);
    addNodeToIndex(id, index);
    if (!setNodeRecipe(id, std::move(recipe_key), {}, std::move(machine_key))) {
        markNodeDirty(id);
    }
    ++m_topologyGen;
    VLOG(3) << "Added node: " << name << " (ID: " << id << ")";
    return id;
}

uint64_t FactoryGraph::addNodeWithParams(
    const std::string& name,
    std::string recipe_key,
    std::string machine_key,
    const std::unordered_map<std::string, gamedata::ParamValue>& initial_params) {
    uint64_t id = m_nextNodeId++;
    size_t index = m_nodes.size();
    m_nodes.emplace_back(name, id);
    addNodeToIndex(id, index);
    if (setNodeRecipeImpl(id, std::move(recipe_key), {}, std::move(machine_key), /*evaluate_now=*/false)) {
        if (Node* node = getNode(id)) {
            for (const auto& [pid, pval] : initial_params) {
                applyNodeParamNoEval(*node, pid, pval);
            }
        }
        evaluateNode(id);
    } else {
        markNodeDirty(id);
    }
    ++m_topologyGen;
    VLOG(3) << "Added node with params: " << name << " (ID: " << id << ")";
    return id;
}

uint64_t FactoryGraph::addVirtualNode(NodeKind kind, const std::string& resource_key, std::string name) {
    if (kind == NodeKind::Recipe || resource_key.empty()) {
        return static_cast<uint64_t>(-1);
    }
    const std::string resolvedRes = m_gameData->resolveResourceId(resource_key);
    const std::string effectiveRes = resolvedRes.empty() ? resource_key : resolvedRes;
    const Resource* res = m_gameData->findResource(effectiveRes);

    if (name.empty()) {
        const std::string resLabel = (res && !res->name.empty()) ? res->name : effectiveRes;
        name = (kind == NodeKind::ResourceSource) ? (resLabel + " Import") : (resLabel + " Export");
    }

    const uint64_t id = m_nextNodeId++;
    const size_t index = m_nodes.size();
    m_nodes.emplace_back(name, id);
    addNodeToIndex(id, index);

    Node& node = m_nodes[index];
    node.kind = kind;
    node.virtual_resource_key = effectiveRes;
    node.is_unresolved = (res == nullptr);

    if (kind == NodeKind::ResourceSource) {
        const uint64_t pid = addPort(effectiveRes, id, "out:0");
        if (Node* n = getNode(id)) {
            n->output_ports.push_back(pid);
        }
    } else {
        const uint64_t pid = addPort(effectiveRes, id, "in:0");
        if (Node* n = getNode(id)) {
            n->input_ports.push_back(pid);
        }
    }

    evaluateNode(id);
    ++m_topologyGen;
    VLOG(3) << "Added virtual node (" << nodeKindToString(kind) << "): " << name << " (ID: " << id << ")";
    return id;
}

void FactoryGraph::restoreNode(const Node& node, const std::vector<Port>& ports) {
    if (node.id >= m_nextNodeId) {
        m_nextNodeId = node.id + 1;
    }
    m_nodes.push_back(node);
    size_t index = m_nodes.size() - 1;
    addNodeToIndex(node.id, index);
    for (const auto& port : ports) {
        if (port.id >= m_nextPortId) {
            m_nextPortId = port.id + 1;
        }
        this->m_ports.push_back(port);
        addPortToIndex(port.id, this->m_ports.size() - 1);
    }
    evaluateNode(node.id);
    ++m_topologyGen;
    VLOG(3) << "Restored node: " << node.name << " (ID: " << node.id << ")";
}

bool FactoryGraph::removeNode(uint64_t node_id) {
    auto map_it = m_nodeIdToIndex.find(node_id);
    if (map_it == m_nodeIdToIndex.end()) {
        return false;
    }

    size_t index = map_it->second;
    Node& node = m_nodes[index];

    std::vector<uint64_t> input_ports = node.input_ports;
    std::vector<uint64_t> output_ports = node.output_ports;

    for (uint64_t port_id : input_ports) {
        removePort(port_id);
    }
    for (uint64_t port_id : output_ports) {
        removePort(port_id);
    }

    size_t last_index = m_nodes.size() - 1;
    if (index != last_index) {
        std::swap(m_nodes[index], m_nodes[last_index]);
        uint64_t swapped_id = m_nodes[index].id;
        m_nodeIdToIndex[swapped_id] = index;
    }

    removeNodeFromIndex(node_id);
    m_nodeEvals.erase(node_id);
    m_dirtyNodes.erase(node_id);
    m_nodes.pop_back();
    ++m_evalGen;
    ++m_topologyGen;
    VLOG(3) << "Removed node ID: " << node_id;
    return true;
}

Node* FactoryGraph::getNode(uint64_t id) {
    auto it = m_nodeIdToIndex.find(id);
    return (it != m_nodeIdToIndex.end()) ? &m_nodes[it->second] : nullptr;
}

const Node* FactoryGraph::getNode(uint64_t id) const {
    auto it = m_nodeIdToIndex.find(id);
    return (it != m_nodeIdToIndex.end()) ? &m_nodes[it->second] : nullptr;
}

bool FactoryGraph::setNodePosition(uint64_t node_id, const Vec2& pos) {
    Node* node = getNode(node_id);
    if (!node) return false;
    const Vec2 sanitized = pos.isFinite() ? pos : Vec2{0.0f, 0.0f};
    if (node->position != sanitized) {
        node->position = sanitized;
        ++m_geometryGen;
    }
    return true;
}

Vec2 FactoryGraph::getNodePosition(uint64_t node_id) const {
    const Node* node = getNode(node_id);
    return node ? node->position : Vec2{0.0f, 0.0f};
}

uint64_t FactoryGraph::addPort(const std::string& resource_key, uint64_t node_id,
                               const std::string& slot_key,
                               std::optional<uint64_t> preassigned_id) {
    uint64_t port_id = 0;
    if (preassigned_id.has_value() && m_portIdToIndex.find(*preassigned_id) == m_portIdToIndex.end()) {
        port_id = *preassigned_id;
        if (port_id >= m_nextPortId) {
            m_nextPortId = port_id + 1;
        }
    } else {
        port_id = m_nextPortId++;
    }
    size_t index = m_ports.size();
    m_ports.emplace_back(port_id, node_id, resource_key, slot_key);
    addPortToIndex(port_id, index);
    markNodeDirty(node_id);
    ++m_topologyGen;
    VLOG(3) << "Added port ID: " << port_id << " (slot: " << slot_key
            << ") to node ID: " << node_id << " with resource: " << resource_key;
    return port_id;
}

bool FactoryGraph::removePort(uint64_t port_id) {
    auto map_it = m_portIdToIndex.find(port_id);
    if (map_it == m_portIdToIndex.end()) {
        return false;
    }

    size_t index = map_it->second;
    uint64_t node_id = m_ports[index].node_id;

    auto range = m_connectionsByPort.equal_range(port_id);
    std::vector<uint64_t> connections_to_remove;
    for (auto it = range.first; it != range.second; ++it) {
        connections_to_remove.push_back(it->second);
    }
    for (uint64_t conn_id : connections_to_remove) {
        removeConnection(conn_id);
    }

    Node* parent_node = getNode(node_id);
    if (parent_node) {
        auto& in_ports = parent_node->input_ports;
        auto in_it = std::find(in_ports.begin(), in_ports.end(), port_id);
        if (in_it != in_ports.end()) {
            in_ports.erase(in_it);
        } else {
            auto& out_ports = parent_node->output_ports;
            auto out_it = std::find(out_ports.begin(), out_ports.end(), port_id);
            if (out_it != out_ports.end()) {
                out_ports.erase(out_it);
            }
        }
    }

    size_t last_index = m_ports.size() - 1;
    if (index != last_index) {
        std::swap(m_ports[index], m_ports[last_index]);
        uint64_t swapped_id = m_ports[index].id;
        m_portIdToIndex[swapped_id] = index;
    }

    removePortFromIndex(port_id);
    m_ports.pop_back();
    markNodeDirty(node_id);
    ++m_topologyGen;

    VLOG(3) << "Removed port ID: " << port_id;
    return true;
}

Port* FactoryGraph::getPort(uint64_t id) {
    auto it = m_portIdToIndex.find(id);
    return (it != m_portIdToIndex.end()) ? &m_ports[it->second] : nullptr;
}

const Port* FactoryGraph::getPort(uint64_t id) const {
    auto it = m_portIdToIndex.find(id);
    return (it != m_portIdToIndex.end()) ? &m_ports[it->second] : nullptr;
}

Port* FactoryGraph::getPortBySlot(uint64_t node_id, const std::string& slot_key) {
    const Node* node = getNode(node_id);
    if (!node) return nullptr;
    for (uint64_t pid : node->input_ports) {
        Port* p = getPort(pid);
        if (p && p->slot_key == slot_key) return p;
    }
    for (uint64_t pid : node->output_ports) {
        Port* p = getPort(pid);
        if (p && p->slot_key == slot_key) return p;
    }
    return nullptr;
}

const Port* FactoryGraph::getPortBySlot(uint64_t node_id, const std::string& slot_key) const {
    const Node* node = getNode(node_id);
    if (!node) return nullptr;
    for (uint64_t pid : node->input_ports) {
        const Port* p = getPort(pid);
        if (p && p->slot_key == slot_key) return p;
    }
    for (uint64_t pid : node->output_ports) {
        const Port* p = getPort(pid);
        if (p && p->slot_key == slot_key) return p;
    }
    return nullptr;
}

uint64_t FactoryGraph::addConnection(uint64_t from_port, uint64_t to_port) {
    if (!isValidConnection(from_port, to_port)) {
        return -1;
    }
    uint64_t id = m_nextConnectionId++;
    size_t index = m_connections.size();
    m_connections.emplace_back(id, from_port, to_port, getPort(from_port)->resource_key, WireState::OK);
    addConnectionToIndex(id, index);
    m_connectionsByPort.insert({from_port, id});
    m_connectionsByPort.insert({to_port, id});
    updateWireState(m_connections[index]);
    ++m_topologyGen;
    VLOG(3) << "Added connection ID: " << id << " from port ID: " << from_port << " to port ID: " << to_port;
    return id;
}

void FactoryGraph::restoreConnection(const Connection& connection) {
    if (connection.id >= m_nextConnectionId) {
        m_nextConnectionId = connection.id + 1;
    }
    m_connections.push_back(connection);
    size_t index = m_connections.size() - 1;
    addConnectionToIndex(connection.id, index);
    m_connectionsByPort.insert({connection.from_port, connection.id});
    m_connectionsByPort.insert({connection.to_port, connection.id});
    updateWireState(m_connections[index]);
    ++m_topologyGen;
    VLOG(3) << "Restored connection ID: " << connection.id
            << " from port ID: " << connection.from_port
            << " to port ID: " << connection.to_port;
}

bool FactoryGraph::removeConnection(uint64_t conn_id) {
    auto it = m_connectionIdToIndex.find(conn_id);
    if (it == m_connectionIdToIndex.end()) {
        VLOG(3) << "No connection found with ID: " << conn_id << " to remove.";
        return false;
    }

    size_t index = it->second;
    uint64_t from_port = m_connections[index].from_port;
    uint64_t to_port = m_connections[index].to_port;

    auto range_from = m_connectionsByPort.equal_range(from_port);
    for (auto multi_it = range_from.first; multi_it != range_from.second; ++multi_it) {
        if (multi_it->second == conn_id) {
            m_connectionsByPort.erase(multi_it);
            break;
        }
    }
    auto range_to = m_connectionsByPort.equal_range(to_port);
    for (auto multi_it = range_to.first; multi_it != range_to.second; ++multi_it) {
        if (multi_it->second == conn_id) {
            m_connectionsByPort.erase(multi_it);
            break;
        }
    }

    size_t last_index = m_connections.size() - 1;
    if (index != last_index) {
        std::swap(m_connections[index], m_connections[last_index]);
        uint64_t swapped_id = m_connections[index].id;
        m_connectionIdToIndex[swapped_id] = index;
    }

    removeConnectionFromIndex(conn_id);
    m_connections.pop_back();
    ++m_topologyGen;
    VLOG(3) << "Removed connection ID: " << conn_id << " from port ID: " << from_port << " to port ID: " << to_port;
    return true;
}

bool FactoryGraph::removeConnection(uint64_t from_port, uint64_t to_port) {
    auto range = m_connectionsByPort.equal_range(from_port);
    for (auto it = range.first; it != range.second; ++it) {
        uint64_t conn_id = it->second;
        auto idx_it = m_connectionIdToIndex.find(conn_id);
        if (idx_it == m_connectionIdToIndex.end()) continue;
        const Connection& c = m_connections[idx_it->second];
        if (c.from_port == from_port && c.to_port == to_port) {
            return removeConnection(conn_id);
        }
    }
    VLOG(3) << "No connection found from port ID: " << from_port << " to port ID: " << to_port << " to remove.";
    return false;
}

Connection* FactoryGraph::getConnection(uint64_t id) {
    auto it = m_connectionIdToIndex.find(id);
    return (it != m_connectionIdToIndex.end()) ? &m_connections[it->second] : nullptr;
}

const Connection* FactoryGraph::getConnection(uint64_t id) const {
    auto it = m_connectionIdToIndex.find(id);
    return (it != m_connectionIdToIndex.end()) ? &m_connections[it->second] : nullptr;
}

Connection* FactoryGraph::getConnection(uint64_t from_port, uint64_t to_port) {
    auto range = m_connectionsByPort.equal_range(from_port);
    for (auto it = range.first; it != range.second; ++it) {
        uint64_t conn_id = it->second;
        auto idx_it = m_connectionIdToIndex.find(conn_id);
        if (idx_it == m_connectionIdToIndex.end()) continue;
        const Connection& c = m_connections[idx_it->second];
        if (c.from_port == from_port && c.to_port == to_port) {
            return getConnection(conn_id);
        }
    }
    return nullptr;
}

const Connection* FactoryGraph::getConnection(uint64_t from_port, uint64_t to_port) const {
    auto range = m_connectionsByPort.equal_range(from_port);
    for (auto it = range.first; it != range.second; ++it) {
        uint64_t conn_id = it->second;
        auto idx_it = m_connectionIdToIndex.find(conn_id);
        if (idx_it == m_connectionIdToIndex.end()) continue;
        const Connection& c = m_connections[idx_it->second];
        if (c.from_port == from_port && c.to_port == to_port) {
            return getConnection(conn_id);
        }
    }
    return nullptr;
}

std::vector<Connection*> FactoryGraph::getConnectionsForPort(uint64_t id) {
    std::vector<Connection*> result;
    auto range = m_connectionsByPort.equal_range(id);
    for (auto it = range.first; it != range.second; ++it) {
        result.push_back(getConnection(it->second));
    }
    return result;
}

std::vector<const Connection*> FactoryGraph::getConnectionsForPort(uint64_t id) const {
    std::vector<const Connection*> result;
    auto range = m_connectionsByPort.equal_range(id);
    for (auto it = range.first; it != range.second; ++it) {
        result.push_back(getConnection(it->second));
    }
    return result;
}

bool FactoryGraph::setConnectionWaypoints(uint64_t conn_id, std::vector<Vec2> waypoints) {
    Connection* conn = getConnection(conn_id);
    if (!conn) return false;
    std::vector<Vec2> sanitized;
    sanitized.reserve(waypoints.size());
    for (const Vec2& wp : waypoints) {
        if (wp.isFinite()) {
            sanitized.push_back(wp);
        }
    }
    conn->waypoints = std::move(sanitized);
    if (conn->label_waypoint_index.has_value() && *conn->label_waypoint_index >= conn->waypoints.size()) {
        conn->label_waypoint_index.reset();
    }
    ++m_geometryGen;
    return true;
}

bool FactoryGraph::setConnectionLabelWaypoint(uint64_t conn_id, std::optional<size_t> label_waypoint_index) {
    Connection* conn = getConnection(conn_id);
    if (!conn) return false;
    if (label_waypoint_index.has_value() && *label_waypoint_index >= conn->waypoints.size()) {
        conn->label_waypoint_index.reset();
        return false;
    }
    conn->label_waypoint_index = label_waypoint_index;
    ++m_geometryGen;
    return true;
}

bool FactoryGraph::insertConnectionWaypoint(uint64_t conn_id, size_t index, const Vec2& pos, bool as_label_waypoint) {
    if (!pos.isFinite()) return false;
    Connection* conn = getConnection(conn_id);
    if (!conn) return false;
    const size_t clamped = std::min(index, conn->waypoints.size());
    conn->waypoints.insert(conn->waypoints.begin() + static_cast<std::ptrdiff_t>(clamped), pos);
    if (as_label_waypoint) {
        conn->label_waypoint_index = clamped;
    } else if (conn->label_waypoint_index.has_value() && clamped <= *conn->label_waypoint_index) {
        ++(*conn->label_waypoint_index);
    }
    ++m_geometryGen;
    return true;
}

bool FactoryGraph::moveConnectionWaypoint(uint64_t conn_id, size_t index, const Vec2& pos) {
    if (!pos.isFinite()) return false;
    Connection* conn = getConnection(conn_id);
    if (!conn || index >= conn->waypoints.size()) return false;
    conn->waypoints[index] = pos;
    ++m_geometryGen;
    return true;
}

bool FactoryGraph::removeConnectionWaypoint(uint64_t conn_id, size_t index) {
    Connection* conn = getConnection(conn_id);
    if (!conn || index >= conn->waypoints.size()) return false;
    conn->waypoints.erase(conn->waypoints.begin() + static_cast<std::ptrdiff_t>(index));
    if (conn->label_waypoint_index.has_value()) {
        if (*conn->label_waypoint_index == index) {
            conn->label_waypoint_index.reset();
        } else if (index < *conn->label_waypoint_index) {
            --(*conn->label_waypoint_index);
        }
    }
    ++m_geometryGen;
    return true;
}

bool FactoryGraph::clearConnectionWaypoints(uint64_t conn_id) {
    Connection* conn = getConnection(conn_id);
    if (!conn) return false;
    conn->waypoints.clear();
    conn->label_waypoint_index.reset();
    ++m_geometryGen;
    return true;
}

void FactoryGraph::clear() {
    m_nodes.clear();
    m_ports.clear();
    m_connections.clear();
    m_subgraphs.clear();
    m_nodeIdToIndex.clear();
    m_portIdToIndex.clear();
    m_connectionIdToIndex.clear();
    m_subgraphIdToIndex.clear();
    m_connectionsByPort.clear();
    m_crossingWaypoints.clear();
    m_preferredMachines.clear();
    m_globals.clear();
    m_globalExprs.clear();
    m_globalExprErrors.clear();
    m_unresolvedGlobals = nlohmann::json::object();
    m_invalidGlobalRaw = nlohmann::json::object();
    m_resolvedGlobalsDirty = true;
    refreshResolvedGlobals();
    m_visibilityDirty = true;
    ++m_globalsRevision;
    ++m_evalGen;
    m_nodeEvals.clear();
    m_dirtyNodes.clear();
    m_allNodesDirty = false;
    m_lastLoadError.clear();
    m_loadWarnings.clear();
    m_warnedUnresolvedParam = false;
    m_rateUnit = m_gameData->units.default_rate;
    m_nextPortId = 0;
    m_nextNodeId = 0;
    m_nextConnectionId = 0;
    m_nextSubgraphId = 1;
    m_activeSubgraphId = kRootSubgraphId;
    ++m_topologyGen;
    VLOG(3) << "Cleared FactoryGraph.";
}

void FactoryGraph::markNodeDirty(uint64_t node_id) {
    if (m_nodeIdToIndex.find(node_id) != m_nodeIdToIndex.end()) {
        m_dirtyNodes.insert(node_id);
    }
}

bool FactoryGraph::hasDirtyNodes() const {
    return m_allNodesDirty || m_resolvedGlobalsDirty || !m_dirtyNodes.empty();
}

void FactoryGraph::evaluateNodeImpl(Node& node, bool updateIncidentWires) {
    const uint64_t node_id = node.id;

    auto commitEval = [&](gamedata::NodeEval eval) {
        NodeEvalEntry& entry = m_nodeEvals[node_id];
        entry.eval = std::move(eval);
        entry.globals_revision = m_globalsRevision;
        entry.kind = node.kind;
        entry.is_unresolved = node.is_unresolved;
        entry.recipe_key = node.selected_recipe_key;
        entry.machine_key = node.machine_key;
        entry.virtual_resource_key = node.virtual_resource_key;
        node.size = computeNodeLayout(node, *m_gameData, NodeDensity::Default, &entry.eval).size;
        if (!m_dirtyNodes.empty()) {
            m_dirtyNodes.erase(node_id);
        }
        if (updateIncidentWires) {
            updateWireStatesForNode(node_id);
        }
    };

    if (node.isVirtualTerminal()) {
        const Resource* res = m_gameData->findResource(node.virtual_resource_key);
        if (node.is_unresolved || res == nullptr) {
            node.is_unresolved = true;
            gamedata::NodeEval unresolvedEval;
            unresolvedEval.status = gamedata::EvalStatus::ERROR;
            unresolvedEval.messages.push_back(gamedata::EvalMessage{
                gamedata::EvalStatus::ERROR,
                "Unresolved resource '" + node.virtual_resource_key + "' on virtual terminal.",
                "resource"
            });
            for (uint64_t pid : node.input_ports) {
                if (Port* p = getPort(pid)) {
                    p->active = false;
                    p->amount_per_craft = 0.0;
                    if (!p->constraint_expr.empty()) {
                        recomputePortConstraintCache(*p);
                    }
                }
            }
            for (uint64_t pid : node.output_ports) {
                if (Port* p = getPort(pid)) {
                    p->active = false;
                    p->amount_per_craft = 0.0;
                    if (!p->constraint_expr.empty()) {
                        recomputePortConstraintCache(*p);
                    }
                }
            }
            commitEval(std::move(unresolvedEval));
            return;
        }

        gamedata::NodeEval eval;
        eval.status = gamedata::EvalStatus::OK;
        eval.craft_time_s = 1.0;

        const bool isSource = (node.kind == NodeKind::ResourceSource);
        const std::string expectedSlot = isSource ? "out:0" : "in:0";
        const std::string expectedDir = isSource ? "out" : "in";
        auto processTerminalPorts = [&](const std::vector<uint64_t>& portIds, bool isExpectedDir) {
            for (uint64_t pid : portIds) {
                Port* p = getPort(pid);
                if (!p) continue;
                if (isExpectedDir && !p->is_unresolved && (p->slot_key == expectedSlot || p->slot_key.empty())) {
                    p->slot_key = expectedSlot;
                    p->resource_key = node.virtual_resource_key;
                    p->amount_per_craft = 1.0;
                    p->active = true;

                    gamedata::EvaluatedPort ep;
                    ep.slot_key = expectedSlot;
                    ep.dir = expectedDir;
                    ep.resource = node.virtual_resource_key;
                    ep.amount_per_craft = 1.0;
                    ep.active = true;
                    eval.ports.push_back(std::move(ep));
                } else {
                    p->active = false;
                    p->amount_per_craft = 0.0;
                }
                if (!p->constraint_expr.empty()) {
                    recomputePortConstraintCache(*p);
                }
                if (!p->constraint_expr_error.empty()) {
                    if (eval.status == gamedata::EvalStatus::OK) {
                        eval.status = gamedata::EvalStatus::WARNING;
                    }
                    eval.messages.push_back(gamedata::EvalMessage{
                        gamedata::EvalStatus::WARNING,
                        "INVALID FORMULA on port '" + p->slot_key + "' constraint ('" +
                            p->constraint_expr + "'): " + p->constraint_expr_error,
                        "ports/" + p->slot_key
                    });
                }
            }
        };
        processTerminalPorts(node.input_ports, !isSource);
        processTerminalPorts(node.output_ports, isSource);

        commitEval(std::move(eval));
        return;
    }

    if (node.is_unresolved) {
        gamedata::NodeEval unresolvedEval;
        unresolvedEval.status = gamedata::EvalStatus::ERROR;
        unresolvedEval.messages.push_back(gamedata::EvalMessage{
            gamedata::EvalStatus::ERROR,
            "Unresolved recipe or machine on node.",
            "node"
        });
        for (uint64_t pid : node.input_ports) {
            if (Port* p = getPort(pid)) {
                p->active = false;
                p->amount_per_craft = 0.0;
            }
        }
        for (uint64_t pid : node.output_ports) {
            if (Port* p = getPort(pid)) {
                p->active = false;
                p->amount_per_craft = 0.0;
            }
        }
        commitEval(std::move(unresolvedEval));
        return;
    }

    gamedata::NodeEval eval = gamedata::evaluateNode(
        *m_gameData, node.machine_key, node.selected_recipe_key,
        node.params, m_resolvedGlobals, node.name);

    if (!node.machine_constraint_expr.empty()) {
        recomputeNodeMachineConstraintCache(node);
    }

    if (!node.invalid_param_raw.empty()) {
        if (eval.status == gamedata::EvalStatus::OK) {
            eval.status = gamedata::EvalStatus::WARNING;
        }
        for (auto it = node.invalid_param_raw.begin(); it != node.invalid_param_raw.end(); ++it) {
            eval.messages.push_back(gamedata::EvalMessage{
                gamedata::EvalStatus::WARNING,
                "Node parameter '" + it.key() + "' failed validation; using schema default.",
                "parameters/" + it.key()
            });
        }
    }

    if (!node.param_expr_errors.empty()) {
        if (eval.status == gamedata::EvalStatus::OK) {
            eval.status = gamedata::EvalStatus::WARNING;
        }
        std::vector<std::string> errKeys;
        errKeys.reserve(node.param_expr_errors.size());
        for (const auto& [k, _] : node.param_expr_errors) errKeys.push_back(k);
        std::sort(errKeys.begin(), errKeys.end());
        for (const std::string& k : errKeys) {
            const std::string exprStr = node.param_exprs.contains(k) ? node.param_exprs.at(k) : "";
            eval.messages.push_back(gamedata::EvalMessage{
                gamedata::EvalStatus::WARNING,
                "INVALID FORMULA on parameter '" + k + "' ('" + exprStr + "'): " + node.param_expr_errors.at(k),
                "parameters/" + k
            });
        }
    }

    if (!node.machine_constraint_error.empty()) {
        if (eval.status == gamedata::EvalStatus::OK) {
            eval.status = gamedata::EvalStatus::WARNING;
        }
        eval.messages.push_back(gamedata::EvalMessage{
            gamedata::EvalStatus::WARNING,
            "INVALID FORMULA on machine constraint ('" + node.machine_constraint_expr + "'): " +
                node.machine_constraint_error,
            "machine_constraint"
        });
    }

    std::unordered_map<std::string, const gamedata::EvaluatedPort*> evalPortBySlot;
    for (const auto& ep : eval.ports) {
        evalPortBySlot[ep.slot_key] = &ep;
    }

    auto updatePortList = [&](const std::vector<uint64_t>& portIds) {
        for (uint64_t pid : portIds) {
            Port* p = getPort(pid);
            if (!p) continue;
            if (p->is_unresolved) {
                p->active = false;
                p->amount_per_craft = 0.0;
                if (!p->constraint_expr.empty()) {
                    recomputePortConstraintCache(*p);
                }
                continue;
            }
            auto it = evalPortBySlot.find(p->slot_key);
            if (it != evalPortBySlot.end()) {
                const gamedata::EvaluatedPort* ep = it->second;
                p->resource_key = ep->resource;
                p->amount_per_craft = ep->amount_per_craft;
                p->active = (eval.status == gamedata::EvalStatus::OK ||
                             eval.status == gamedata::EvalStatus::WARNING) &&
                            ep->active &&
                            (ep->amount_per_craft > 1e-9);
            } else {
                p->active = false;
                p->amount_per_craft = 0.0;
            }
            if (!p->constraint_expr.empty()) {
                recomputePortConstraintCache(*p);
            }
            if (!p->constraint_expr_error.empty()) {
                if (eval.status == gamedata::EvalStatus::OK) {
                    eval.status = gamedata::EvalStatus::WARNING;
                }
                eval.messages.push_back(gamedata::EvalMessage{
                    gamedata::EvalStatus::WARNING,
                    "INVALID FORMULA on port '" + p->slot_key + "' constraint ('" +
                        p->constraint_expr + "'): " + p->constraint_expr_error,
                    "ports/" + p->slot_key
                });
            }
        }
    };

    updatePortList(node.input_ports);
    updatePortList(node.output_ports);

    commitEval(std::move(eval));
}

void FactoryGraph::evaluateNode(uint64_t node_id) {
    Node* node = getNode(node_id);
    if (!node) return;
    if (m_resolvedGlobalsDirty) {
        refreshResolvedGlobals();
    }
    ++m_evalGen;
    evaluateNodeImpl(*node, /*updateIncidentWires=*/true);
}

void FactoryGraph::evaluateDirtyNodes() {
    if (m_resolvedGlobalsDirty) {
        refreshResolvedGlobals();
        m_allNodesDirty = true;
    }
    if (m_allNodesDirty) {
        evaluateAllNodes();
        return;
    }

    std::vector<size_t> dirtyIndices;
    if (!m_dirtyNodes.empty()) {
        dirtyIndices.reserve(m_dirtyNodes.size());
    }

    for (size_t i = 0; i < m_nodes.size(); ++i) {
        const Node& node = m_nodes[i];
        bool needsEval = (!m_dirtyNodes.empty() && m_dirtyNodes.count(node.id) > 0);
        if (!needsEval) {
            auto it = m_nodeEvals.find(node.id);
            if (it == m_nodeEvals.end()) {
                needsEval = true;
            } else {
                const NodeEvalEntry& entry = it->second;
                if (entry.globals_revision != m_globalsRevision ||
                    entry.kind != node.kind ||
                    entry.is_unresolved != node.is_unresolved ||
                    entry.recipe_key != node.selected_recipe_key ||
                    entry.machine_key != node.machine_key ||
                    entry.virtual_resource_key != node.virtual_resource_key) {
                    needsEval = true;
                }
            }
        }
        if (needsEval) {
            dirtyIndices.push_back(i);
        }
    }

    m_dirtyNodes.clear();
    if (dirtyIndices.empty()) {
        return;
    }

    ++m_evalGen;
    const bool bulkWirePass = (dirtyIndices.size() * 4 >= m_nodes.size()) && (dirtyIndices.size() > 16);
    for (size_t idx : dirtyIndices) {
        evaluateNodeImpl(m_nodes[idx], /*updateIncidentWires=*/!bulkWirePass);
    }
    if (bulkWirePass) {
        updateWireStates();
    }
}

void FactoryGraph::evaluateAllNodes() {
    if (m_resolvedGlobalsDirty) {
        refreshResolvedGlobals();
    }
    ++m_evalGen;
    for (Node& node : m_nodes) {
        evaluateNodeImpl(node, /*updateIncidentWires=*/false);
    }
    m_dirtyNodes.clear();
    m_allNodesDirty = false;
    updateWireStates();
}

void FactoryGraph::updateWireState(Connection& conn) {
    const Port* fromPort = getPort(conn.from_port);
    const Port* toPort = getPort(conn.to_port);
    if (!fromPort || !toPort) {
        conn.state = WireState::INVALID;
        return;
    }
    const Node* fromNode = getNode(fromPort->node_id);
    const Node* toNode = getNode(toPort->node_id);
    if (!fromNode || !toNode) {
        conn.state = WireState::INVALID;
        return;
    }
    const bool fromMuted = fromNode->muted ||
        (fromNode->subgraph_id != kRootSubgraphId && isSubgraphEffectivelyMuted(fromNode->subgraph_id));
    const bool toMuted = toNode->muted ||
        (toNode->subgraph_id != kRootSubgraphId && isSubgraphEffectivelyMuted(toNode->subgraph_id));
    if (fromMuted || toMuted || !fromPort->active || !toPort->active) {
        conn.state = WireState::INACTIVE;
        return;
    }
    if (fromPort->resource_key.empty() || toPort->resource_key.empty() ||
        fromPort->resource_key != toPort->resource_key) {
        conn.state = WireState::INVALID;
        return;
    }
    conn.state = WireState::OK;
    conn.resource_key = fromPort->resource_key;
}

void FactoryGraph::updateWireStatesForNode(uint64_t node_id) {
    const Node* node = getNode(node_id);
    if (!node) return;
    auto updateForPort = [&](uint64_t port_id) {
        auto range = m_connectionsByPort.equal_range(port_id);
        for (auto it = range.first; it != range.second; ++it) {
            if (Connection* conn = getConnection(it->second)) {
                updateWireState(*conn);
            }
        }
    };
    for (uint64_t pid : node->input_ports) updateForPort(pid);
    for (uint64_t pid : node->output_ports) updateForPort(pid);
}

void FactoryGraph::updateWireStates() {
    if (m_subgraphs.empty()) {
        for (auto& conn : m_connections) {
            updateWireState(conn);
        }
        return;
    }

    std::unordered_set<uint64_t> mutedSubgraphs;
    for (const Subgraph& sg : m_subgraphs) {
        if (isSubgraphEffectivelyMuted(sg.id)) {
            mutedSubgraphs.insert(sg.id);
        }
    }

    for (auto& conn : m_connections) {
        const Port* fromPort = getPort(conn.from_port);
        const Port* toPort = getPort(conn.to_port);
        if (!fromPort || !toPort) {
            conn.state = WireState::INVALID;
            continue;
        }
        const Node* fromNode = getNode(fromPort->node_id);
        const Node* toNode = getNode(toPort->node_id);
        if (!fromNode || !toNode) {
            conn.state = WireState::INVALID;
            continue;
        }
        const bool fromMuted = fromNode->muted ||
            (fromNode->subgraph_id != kRootSubgraphId && mutedSubgraphs.count(fromNode->subgraph_id) > 0);
        const bool toMuted = toNode->muted ||
            (toNode->subgraph_id != kRootSubgraphId && mutedSubgraphs.count(toNode->subgraph_id) > 0);
        if (fromMuted || toMuted || !fromPort->active || !toPort->active) {
            conn.state = WireState::INACTIVE;
            continue;
        }
        if (fromPort->resource_key.empty() || toPort->resource_key.empty() ||
            fromPort->resource_key != toPort->resource_key) {
            conn.state = WireState::INVALID;
            continue;
        }
        conn.state = WireState::OK;
        conn.resource_key = fromPort->resource_key;
    }
}

const gamedata::NodeEval* FactoryGraph::getNodeEval(uint64_t node_id) const {
    auto it = m_nodeEvals.find(node_id);
    return (it != m_nodeEvals.end()) ? &it->second.eval : nullptr;
}

bool FactoryGraph::applyNodeParamNoEval(Node& node, const std::string& param_id, const gamedata::ParamValue& value) {
    if (node.is_unresolved || node.isVirtualTerminal()) {
        return false;
    }

    const gamedata::Machine* machine = m_gameData->findMachine(node.machine_key);
    const gamedata::Profile* profile =
        machine ? m_gameData->findProfile(machine->profile) : m_gameData->findProfile("default");
    if (!profile) {
        return false;
    }
    if (std::find(profile->params.begin(), profile->params.end(), param_id) == profile->params.end()) {
        return false;
    }
    const gamedata::ParameterDef* pdef = m_gameData->findParameter(param_id);
    if (pdef == nullptr) {
        return false;
    }

    node.params[param_id] = value;
    if ((pdef->type == gamedata::ParameterType::Number || pdef->type == gamedata::ParameterType::Int) &&
        value.isNumber() && std::isfinite(value.asNumber())) {
        node.param_exprs[param_id] =
            expr::formatNumberAsFormula(value.asNumber(), pdef->type == gamedata::ParameterType::Int);
        node.param_expr_errors.erase(param_id);
    }
    if (node.invalid_param_raw.is_object() && node.invalid_param_raw.contains(param_id)) {
        node.invalid_param_raw.erase(param_id);
    }
    return true;
}

bool FactoryGraph::setNodeParam(uint64_t node_id, const std::string& param_id, const gamedata::ParamValue& value) {
    Node* node = getNode(node_id);
    if (!node || !applyNodeParamNoEval(*node, param_id, value)) {
        return false;
    }
    evaluateNode(node_id);
    return true;
}

bool FactoryGraph::setNodeParamExpr(uint64_t node_id, const std::string& param_id,
                                    const std::optional<std::string>& exprOpt) {
    Node* node = getNode(node_id);
    if (!node || node->is_unresolved || node->isVirtualTerminal()) {
        return false;
    }

    const gamedata::Machine* machine = m_gameData->findMachine(node->machine_key);
    const gamedata::Profile* profile =
        machine ? m_gameData->findProfile(machine->profile) : m_gameData->findProfile("default");
    if (!profile) {
        return false;
    }
    if (std::find(profile->params.begin(), profile->params.end(), param_id) == profile->params.end()) {
        return false;
    }
    const gamedata::ParameterDef* pdef = m_gameData->findParameter(param_id);
    if (pdef == nullptr ||
        (pdef->type != gamedata::ParameterType::Number && pdef->type != gamedata::ParameterType::Int)) {
        return false;
    }

    if (node->invalid_param_raw.is_object() && node->invalid_param_raw.contains(param_id)) {
        node->invalid_param_raw.erase(param_id);
    }

    if (!exprOpt.has_value() || expr::trimMathExpr(*exprOpt).empty()) {
        node->param_exprs.erase(param_id);
        node->param_expr_errors.erase(param_id);
        node->params.erase(param_id);
        evaluateNode(node_id);
        return true;
    }

    const std::string trimmed = expr::trimMathExpr(*exprOpt);
    node->param_exprs[param_id] = trimmed;

    const expr::UserMathEvalResult res = expr::evalUserMathExpr(trimmed);
    if (res.ok) {
        node->param_expr_errors.erase(param_id);
        node->params[param_id] = gamedata::ParamValue::number(res.value);
    } else {
        node->param_expr_errors[param_id] = res.error;
        node->params.erase(param_id);
    }

    evaluateNode(node_id);
    return true;
}

std::optional<gamedata::ParamValue> FactoryGraph::getNodeParam(uint64_t node_id, const std::string& param_id) const {
    const Node* node = getNode(node_id);
    if (!node) return std::nullopt;
    auto it = node->params.find(param_id);
    if (it != node->params.end()) {
        return it->second;
    }
    if (const auto* eval = getNodeEval(node_id)) {
        auto rit = eval->resolved_params.find(param_id);
        if (rit != eval->resolved_params.end()) {
            return rit->second;
        }
    }
    return std::nullopt;
}

std::optional<std::string> FactoryGraph::getNodeParamExpr(uint64_t node_id, const std::string& param_id) const {
    const Node* node = getNode(node_id);
    if (!node) return std::nullopt;
    if (auto it = node->param_exprs.find(param_id); it != node->param_exprs.end()) {
        return it->second;
    }
    return std::nullopt;
}

std::string FactoryGraph::getNodeParamExprError(uint64_t node_id, const std::string& param_id) const {
    const Node* node = getNode(node_id);
    if (!node) return {};
    if (auto it = node->param_expr_errors.find(param_id); it != node->param_expr_errors.end()) {
        return it->second;
    }
    return {};
}

bool FactoryGraph::setGlobalParam(const std::string& id, const gamedata::ParamValue& value) {
    const gamedata::ParameterDef* def = m_gameData->findGlobal(id);
    if (!def) {
        return false;
    }
    m_globals[id] = value;
    if ((def->type == gamedata::ParameterType::Number || def->type == gamedata::ParameterType::Int) &&
        value.isNumber() && std::isfinite(value.asNumber())) {
        m_globalExprs[id] =
            expr::formatNumberAsFormula(value.asNumber(), def->type == gamedata::ParameterType::Int);
        m_globalExprErrors.erase(id);
    }
    if (m_invalidGlobalRaw.is_object() && m_invalidGlobalRaw.contains(id)) {
        m_invalidGlobalRaw.erase(id);
    }
    m_visibilityDirty = true;
    m_resolvedGlobalsDirty = true;
    ++m_globalsRevision;
    refreshResolvedGlobals();
    evaluateAllNodes();
    return true;
}

bool FactoryGraph::setGlobalParamExpr(const std::string& id, const std::optional<std::string>& exprOpt) {
    const gamedata::ParameterDef* def = m_gameData->findGlobal(id);
    if (!def ||
        (def->type != gamedata::ParameterType::Number && def->type != gamedata::ParameterType::Int)) {
        return false;
    }

    if (m_invalidGlobalRaw.is_object() && m_invalidGlobalRaw.contains(id)) {
        m_invalidGlobalRaw.erase(id);
    }

    if (!exprOpt.has_value() || expr::trimMathExpr(*exprOpt).empty()) {
        m_globalExprs.erase(id);
        m_globalExprErrors.erase(id);
        m_globals.erase(id);
    } else {
        const std::string trimmed = expr::trimMathExpr(*exprOpt);
        m_globalExprs[id] = trimmed;
        const expr::UserMathEvalResult res = expr::evalUserMathExpr(trimmed);
        if (res.ok) {
            m_globalExprErrors.erase(id);
            m_globals[id] = gamedata::ParamValue::number(res.value);
        } else {
            m_globalExprErrors[id] = res.error;
            m_globals.erase(id);
        }
    }

    m_visibilityDirty = true;
    m_resolvedGlobalsDirty = true;
    ++m_globalsRevision;
    refreshResolvedGlobals();
    evaluateAllNodes();
    return true;
}

bool FactoryGraph::clearGlobalParam(const std::string& id) {
    const gamedata::ParameterDef* def = m_gameData->findGlobal(id);
    if (!def) {
        return false;
    }
    bool changed = m_globals.erase(id) > 0;
    if (m_globalExprs.erase(id) > 0) {
        changed = true;
    }
    if (m_globalExprErrors.erase(id) > 0) {
        changed = true;
    }
    if (m_invalidGlobalRaw.is_object() && m_invalidGlobalRaw.erase(id) > 0) {
        changed = true;
    }
    if (changed) {
        m_visibilityDirty = true;
        m_resolvedGlobalsDirty = true;
        ++m_globalsRevision;
        refreshResolvedGlobals();
        evaluateAllNodes();
    }
    return true;
}

std::optional<std::string> FactoryGraph::getGlobalParamExpr(const std::string& id) const {
    if (auto it = m_globalExprs.find(id); it != m_globalExprs.end()) {
        return it->second;
    }
    return std::nullopt;
}

std::string FactoryGraph::getGlobalParamExprError(const std::string& id) const {
    if (auto it = m_globalExprErrors.find(id); it != m_globalExprErrors.end()) {
        return it->second;
    }
    return {};
}

const gamedata::EntityVisibility& FactoryGraph::getEntityVisibility() const {
    if (m_visibilityDirty) {
        ++m_visibilityRevision;
        m_entityVisibility = gamedata::evaluateEntityVisibility(
            *m_gameData, m_resolvedGlobals, m_visibilityRevision);
        m_visibilityDirty = false;
    }
    return m_entityVisibility;
}

bool FactoryGraph::isMachineVisibleForRecipe(std::string_view machineId, std::string_view recipeId) const {
    return gamedata::isMachineVisibleForRecipe(
        *m_gameData, getEntityVisibility(), m_resolvedGlobals, machineId, recipeId);
}

void FactoryGraph::refreshResolvedGlobals() {
    std::unordered_set<std::string> invalidRawGlobalIds;
    if (m_invalidGlobalRaw.is_object()) {
        for (auto it = m_invalidGlobalRaw.begin(); it != m_invalidGlobalRaw.end(); ++it) {
            invalidRawGlobalIds.insert(it.key());
        }
    }
    for (const auto& [gid, _] : m_globalExprErrors) {
        invalidRawGlobalIds.insert(gid);
    }
    m_resolvedGlobals = gamedata::resolveProjectGlobals(*m_gameData, m_globals, invalidRawGlobalIds);
    for (const auto& [gid, err] : m_globalExprErrors) {
        const std::string exprStr = m_globalExprs.contains(gid) ? m_globalExprs.at(gid) : "";
        auto& msgs = m_resolvedGlobals.messages_by_global[gid];
        msgs.clear();
        msgs.push_back(gamedata::EvalMessage{
            gamedata::EvalStatus::WARNING,
            "INVALID FORMULA on global '" + gid + "' ('" + exprStr + "'): " + err,
            "globals/" + gid
        });
        if (m_resolvedGlobals.status_by_global[gid] == gamedata::EvalStatus::OK) {
            m_resolvedGlobals.status_by_global[gid] = gamedata::EvalStatus::WARNING;
        }
    }
    m_resolvedGlobalsDirty = false;
}

void FactoryGraph::recomputePortConstraintCache(Port& port) const {
    const std::string trimmed = expr::trimMathExpr(port.constraint_expr);
    if (trimmed.empty()) {
        port.constraint_expr.clear();
        port.constraint_expr_error.clear();
        port.user_constraint = -1.0;
        return;
    }
    expr::UserMathOptions opts;
    opts.allow_negative = false;
    opts.si_unit = resourceSiUnitSpec(port.resource_key);
    const expr::UserMathEvalResult res = expr::evalUserMathExpr(trimmed, opts);
    if (res.ok) {
        port.constraint_expr_error.clear();
        port.user_constraint = fromResourceDisplayRateInUnit(port.resource_key, res.value, port.constraint_expr_unit);
    } else {
        port.constraint_expr_error = res.error;
        port.user_constraint = -1.0;
    }
}

void FactoryGraph::recomputeNodeMachineConstraintCache(Node& node) const {
    const std::string trimmed = expr::trimMathExpr(node.machine_constraint_expr);
    if (trimmed.empty()) {
        node.machine_constraint_expr.clear();
        node.machine_constraint_error.clear();
        node.machine_constraint = -1.0;
        return;
    }
    expr::UserMathOptions opts;
    opts.allow_negative = false;
    const expr::UserMathEvalResult res = expr::evalUserMathExpr(trimmed, opts);
    if (res.ok) {
        node.machine_constraint_error.clear();
        node.machine_constraint = res.value;
    } else {
        node.machine_constraint_error = res.error;
        node.machine_constraint = -1.0;
    }
}

std::optional<gamedata::ParamValue> FactoryGraph::getGlobalParam(const std::string& id) const {
    auto it = m_globals.find(id);
    if (it != m_globals.end()) {
        return it->second;
    }
    auto rit = m_resolvedGlobals.resolved_values.find(id);
    if (rit != m_resolvedGlobals.resolved_values.end()) {
        return rit->second;
    }
    return std::nullopt;
}

void FactoryGraph::migrateNodeParams(Node& node, const std::string& /*oldMachineKey*/,
                                     const std::string& oldRecipeKey,
                                     const std::string& newMachineKey,
                                     const std::string& newRecipeKey) const {
    auto defaults = gamedata::resolveInitialNodeParams(*m_gameData, newMachineKey, newRecipeKey, &m_resolvedGlobals);
    auto makeDefaultExprIfNumeric = [&](const std::string& pid, const gamedata::ParamValue& pv,
                                        std::unordered_map<std::string, std::string>& targetExprs) {
        const gamedata::ParameterDef* pdef = m_gameData->findParameter(pid);
        if (pdef &&
            (pdef->type == gamedata::ParameterType::Number || pdef->type == gamedata::ParameterType::Int) &&
            pv.isNumber() && std::isfinite(pv.asNumber())) {
            targetExprs[pid] = expr::formatNumberAsFormula(
                pv.asNumber(), pdef->type == gamedata::ParameterType::Int);
        }
    };

    if (oldRecipeKey.empty() && node.params.empty() && node.param_exprs.empty() && node.invalid_param_raw.empty()) {
        node.params = std::move(defaults);
        node.param_exprs.clear();
        node.param_expr_errors.clear();
        for (const auto& [pid, pv] : node.params) {
            makeDefaultExprIfNumeric(pid, pv, node.param_exprs);
        }
        return;
    }

    const gamedata::Machine* newMachine = m_gameData->findMachine(newMachineKey);
    const gamedata::Profile* newProfile =
        newMachine ? m_gameData->findProfile(newMachine->profile) : m_gameData->findProfile("default");

    std::unordered_map<std::string, gamedata::ParamValue> migrated;
    std::unordered_map<std::string, std::string> migratedExprs;
    std::unordered_map<std::string, std::string> migratedExprErrors;
    nlohmann::json prunedInvalidRaw = nlohmann::json::object();
    if (newProfile) {
        for (const std::string& pid : newProfile->params) {
            auto exprIt = node.param_exprs.find(pid);
            auto errIt = node.param_expr_errors.find(pid);
            auto curIt = node.params.find(pid);
            auto defIt = defaults.find(pid);

            if (exprIt != node.param_exprs.end()) {
                migratedExprs[pid] = exprIt->second;
                if (errIt != node.param_expr_errors.end()) {
                    migratedExprErrors[pid] = errIt->second;
                } else if (curIt != node.params.end()) {
                    migrated[pid] = curIt->second;
                }
            } else if (curIt != node.params.end()) {
                migrated[pid] = curIt->second;
                makeDefaultExprIfNumeric(pid, curIt->second, migratedExprs);
            } else if (defIt != defaults.end()) {
                migrated[pid] = defIt->second;
                makeDefaultExprIfNumeric(pid, defIt->second, migratedExprs);
            }
            if (node.invalid_param_raw.is_object() &&
                node.invalid_param_raw.contains(pid) &&
                m_gameData->findParameter(pid) != nullptr) {
                prunedInvalidRaw[pid] = node.invalid_param_raw[pid];
            }
        }
    }

    node.params = std::move(migrated);
    node.param_exprs = std::move(migratedExprs);
    node.param_expr_errors = std::move(migratedExprErrors);
    node.invalid_param_raw = std::move(prunedInvalidRaw);
}

bool FactoryGraph::setNodeRecipe(uint64_t node_id, const std::string& recipe_key,
                                 const std::unordered_map<std::string, uint64_t>& preassigned_port_ids,
                                 std::string preferred_machine_key) {
    return setNodeRecipeImpl(node_id, recipe_key, preassigned_port_ids, std::move(preferred_machine_key),
                             /*evaluate_now=*/true);
}

bool FactoryGraph::setNodeRecipeImpl(uint64_t node_id, const std::string& recipe_key,
                                     const std::unordered_map<std::string, uint64_t>& preassigned_port_ids,
                                     std::string preferred_machine_key,
                                     bool evaluate_now) {
    Node* node = getNode(node_id);
    if (!node || node->isVirtualTerminal()) {
        return false;
    }
    const gamedata::Recipe* recipe = m_gameData->findRecipe(recipe_key);
    if (!recipe) {
        return false;
    }

    std::string oldRecipeKey = node->selected_recipe_key;
    std::string oldMachineKey = node->machine_key;

    node->selected_recipe_key = recipe_key;
    node->is_unresolved = false;
    node->unresolved_json = nlohmann::json::object();
    ++m_topologyGen;

    if (m_resolvedGlobalsDirty) {
        refreshResolvedGlobals();
    }

    if (!recipe->compatible_machine_ids.empty()) {
        const bool useExplicitMachine =
            !preferred_machine_key.empty() &&
            m_gameData->canMachineRunRecipe(preferred_machine_key, recipe_key);
        if (useExplicitMachine) {
            node->machine_key = std::move(preferred_machine_key);
        } else {
            std::vector<std::string> visibleMachines;
            visibleMachines.reserve(recipe->compatible_machine_ids.size());
            for (const auto& mid : recipe->compatible_machine_ids) {
                if (isMachineVisibleForRecipe(mid, recipe_key)) {
                    visibleMachines.push_back(mid);
                }
            }
            node->machine_key = resolvePreferredMachine(
                !visibleMachines.empty() ? visibleMachines : recipe->compatible_machine_ids);
        }
    } else {
        node->machine_key = "";
    }

    migrateNodeParams(*node, oldMachineKey, oldRecipeKey, node->machine_key, node->selected_recipe_key);

    std::vector<uint64_t> old_ports;
    old_ports.reserve(node->input_ports.size() + node->output_ports.size());
    old_ports.insert(old_ports.end(), node->input_ports.begin(), node->input_ports.end());
    old_ports.insert(old_ports.end(), node->output_ports.begin(), node->output_ports.end());
    for (uint64_t pid : old_ports) {
        removePort(pid);
    }
    node->input_ports.clear();
    node->output_ports.clear();

    auto findPreassigned = [&](const std::string& slotKey) -> std::optional<uint64_t> {
        auto it = preassigned_port_ids.find(slotKey);
        if (it != preassigned_port_ids.end()) return it->second;
        return std::nullopt;
    };

    for (size_t i = 0; i < recipe->in.size(); ++i) {
        std::string slotKey = recipe->in[i].slot_key.empty()
                                  ? ("in:" + std::to_string(i))
                                  : recipe->in[i].slot_key;
        std::string resKey = recipe->in[i].res.value_or("");
        uint64_t port_id = addPort(resKey, node_id, slotKey, findPreassigned(slotKey));
        node->input_ports.push_back(port_id);
    }

    const gamedata::Machine* machine = m_gameData->findMachine(node->machine_key);
    const gamedata::MachineProfile* profile =
        machine ? m_gameData->findProfile(machine->profile) : m_gameData->findProfile("default");

    if (profile) {
        for (const auto& ep : profile->extra_ports) {
            if (ep.dir == "in") {
                std::string slotKey = ep.slot_key.empty() ? ("xin:" + ep.id) : ep.slot_key;
                std::string resKey = ep.resource.value_or("");
                uint64_t port_id = addPort(resKey, node_id, slotKey, findPreassigned(slotKey));
                node->input_ports.push_back(port_id);
            }
        }
    }

    for (size_t i = 0; i < recipe->out.size(); ++i) {
        std::string slotKey = recipe->out[i].slot_key.empty()
                                  ? ("out:" + std::to_string(i))
                                  : recipe->out[i].slot_key;
        std::string resKey = recipe->out[i].res.value_or("");
        uint64_t port_id = addPort(resKey, node_id, slotKey, findPreassigned(slotKey));
        node->output_ports.push_back(port_id);
    }

    if (profile) {
        for (const auto& ep : profile->extra_ports) {
            if (ep.dir == "out") {
                std::string slotKey = ep.slot_key.empty() ? ("xout:" + ep.id) : ep.slot_key;
                std::string resKey = ep.resource.value_or("");
                uint64_t port_id = addPort(resKey, node_id, slotKey, findPreassigned(slotKey));
                node->output_ports.push_back(port_id);
            }
        }
    }

    if (evaluate_now) {
        evaluateNode(node_id);
    }
    VLOG(3) << "Set recipe '" << recipe_key << "' for node ID: " << node_id;
    return true;
}

ReplaceRecipeResult FactoryGraph::replaceNodeRecipe(
    uint64_t node_id, const std::string& recipe_key,
    const std::unordered_map<std::string, uint64_t>& preassigned_port_ids,
    std::string preferred_machine_key) {
    ReplaceRecipeResult result;
    Node* node = getNode(node_id);
    if (!node || node->isVirtualTerminal()) {
        return result;
    }
    const std::string resolvedRecipeKey = m_gameData->resolveRecipeId(recipe_key);
    const std::string effectiveRecipeKey = resolvedRecipeKey.empty() ? recipe_key : resolvedRecipeKey;
    const gamedata::Recipe* recipe = m_gameData->findRecipe(effectiveRecipeKey);
    if (!recipe) {
        return result;
    }

    const std::string oldRecipeKey = node->selected_recipe_key;
    const std::string oldMachineKey = node->machine_key;
    const gamedata::Recipe* oldRecipe = m_gameData->findRecipe(oldRecipeKey);

    const bool shouldAutoRename =
        node->is_unresolved ||
        node->name.empty() ||
        node->name == "Unresolved" ||
        node->name == oldRecipeKey ||
        (oldRecipe != nullptr && node->name == oldRecipe->name);

    auto inferEffectiveResource = [&](uint64_t portId) -> std::string {
        const Port* p = getPort(portId);
        if (!p) return {};
        if (!p->resource_key.empty()) {
            const std::string resolved = m_gameData->resolveResourceId(p->resource_key);
            return resolved.empty() ? p->resource_key : resolved;
        }
        // Unresolved ports often have an empty resource_key; infer from attached peer ports or saved conn resource_key.
        const auto conns = getConnectionsForPort(portId);
        for (const Connection* c : conns) {
            if (!c) continue;
            const uint64_t peerPortId = (c->from_port == portId) ? c->to_port : c->from_port;
            if (const Port* peer = getPort(peerPortId); peer && !peer->resource_key.empty()) {
                const std::string resolved = m_gameData->resolveResourceId(peer->resource_key);
                return resolved.empty() ? peer->resource_key : resolved;
            }
        }
        for (const Connection* c : conns) {
            if (!c || c->resource_key.empty()) continue;
            const std::string resolved = m_gameData->resolveResourceId(c->resource_key);
            return resolved.empty() ? c->resource_key : resolved;
        }
        return {};
    };

    struct OldPortInfo {
        uint64_t id = 0;
        std::string slot_key;
        std::string effective_res;
        bool is_input = true;
    };
    std::vector<OldPortInfo> oldInputs;
    oldInputs.reserve(node->input_ports.size());
    for (uint64_t pid : node->input_ports) {
        if (const Port* p = getPort(pid)) {
            oldInputs.push_back({pid, p->slot_key, inferEffectiveResource(pid), true});
        }
    }
    std::vector<OldPortInfo> oldOutputs;
    oldOutputs.reserve(node->output_ports.size());
    for (uint64_t pid : node->output_ports) {
        if (const Port* p = getPort(pid)) {
            oldOutputs.push_back({pid, p->slot_key, inferEffectiveResource(pid), false});
        }
    }

    // Select target machine
    if (m_resolvedGlobalsDirty) {
        refreshResolvedGlobals();
    }
    std::string newMachineKey;
    if (!recipe->compatible_machine_ids.empty()) {
        const std::string resolvedPref = preferred_machine_key.empty()
            ? std::string{}
            : m_gameData->resolveMachineId(preferred_machine_key);
        const std::string effPref = resolvedPref.empty() ? preferred_machine_key : resolvedPref;
        const std::string resolvedOldMach = oldMachineKey.empty()
            ? std::string{}
            : m_gameData->resolveMachineId(oldMachineKey);
        const std::string effOldMach = resolvedOldMach.empty() ? oldMachineKey : resolvedOldMach;

        if (!effPref.empty() && m_gameData->canMachineRunRecipe(effPref, effectiveRecipeKey)) {
            newMachineKey = effPref;
        } else if (!effOldMach.empty() && m_gameData->canMachineRunRecipe(effOldMach, effectiveRecipeKey)) {
            newMachineKey = effOldMach;
        } else {
            std::vector<std::string> visibleMachines;
            visibleMachines.reserve(recipe->compatible_machine_ids.size());
            for (const auto& mid : recipe->compatible_machine_ids) {
                if (isMachineVisibleForRecipe(mid, effectiveRecipeKey)) {
                    visibleMachines.push_back(mid);
                }
            }
            newMachineKey = resolvePreferredMachine(
                !visibleMachines.empty() ? visibleMachines : recipe->compatible_machine_ids);
        }
    }

    node->selected_recipe_key = effectiveRecipeKey;
    node->machine_key = newMachineKey;
    node->is_unresolved = false;
    node->unresolved_json = nlohmann::json::object();
    if (shouldAutoRename) {
        node->name = recipe->name.empty() ? effectiveRecipeKey : recipe->name;
    }

    migrateNodeParams(*node, oldMachineKey, oldRecipeKey, node->machine_key, node->selected_recipe_key);

    // Pre-evaluate to know dynamic res_expr resources when matching ports
    const gamedata::NodeEval previewEval = gamedata::evaluateNode(
        *m_gameData, node->machine_key, node->selected_recipe_key, node->params, m_resolvedGlobals, node->name);
    std::unordered_map<std::string, std::string> evalSlotResource;
    for (const auto& ep : previewEval.ports) {
        if (!ep.slot_key.empty() && !ep.resource.empty()) {
            evalSlotResource[ep.slot_key] = ep.resource;
        }
    }

    struct NewSlotSpec {
        std::string slot_key;
        std::string resource_key;
        bool is_input = true;
    };
    const gamedata::Machine* machine = m_gameData->findMachine(node->machine_key);
    const gamedata::MachineProfile* profile =
        machine ? m_gameData->findProfile(machine->profile) : m_gameData->findProfile("default");

    auto resolveNewSlotRes = [&](const std::string& slotKey, const std::optional<std::string>& staticRes) -> std::string {
        if (auto it = evalSlotResource.find(slotKey); it != evalSlotResource.end()) {
            return it->second;
        }
        return staticRes.value_or("");
    };

    std::vector<NewSlotSpec> newInputs;
    for (size_t i = 0; i < recipe->in.size(); ++i) {
        std::string sk = recipe->in[i].slot_key.empty() ? ("in:" + std::to_string(i)) : recipe->in[i].slot_key;
        newInputs.push_back({sk, resolveNewSlotRes(sk, recipe->in[i].res), true});
    }
    if (profile) {
        for (const auto& ep : profile->extra_ports) {
            if (ep.dir == "in") {
                std::string sk = ep.slot_key.empty() ? ("xin:" + ep.id) : ep.slot_key;
                newInputs.push_back({sk, resolveNewSlotRes(sk, ep.resource), true});
            }
        }
    }

    std::vector<NewSlotSpec> newOutputs;
    for (size_t i = 0; i < recipe->out.size(); ++i) {
        std::string sk = recipe->out[i].slot_key.empty() ? ("out:" + std::to_string(i)) : recipe->out[i].slot_key;
        newOutputs.push_back({sk, resolveNewSlotRes(sk, recipe->out[i].res), false});
    }
    if (profile) {
        for (const auto& ep : profile->extra_ports) {
            if (ep.dir == "out") {
                std::string sk = ep.slot_key.empty() ? ("xout:" + ep.id) : ep.slot_key;
                newOutputs.push_back({sk, resolveNewSlotRes(sk, ep.resource), false});
            }
        }
    }

    auto findPreassigned = [&](const std::string& slotKey) -> std::optional<uint64_t> {
        auto it = preassigned_port_ids.find(slotKey);
        if (it != preassigned_port_ids.end()) return it->second;
        return std::nullopt;
    };

    std::unordered_set<uint64_t> reusedPortIds;
    auto matchDirection = [&](const std::vector<OldPortInfo>& olds,
                              const std::vector<NewSlotSpec>& news,
                              std::vector<uint64_t>& outPortIds) {
        std::vector<std::optional<size_t>> matchedOldForNew(news.size(), std::nullopt);
        std::vector<bool> oldUsed(olds.size(), false);

        // Pass 1: Exact (slot_key, resource_key) match
        for (size_t ni = 0; ni < news.size(); ++ni) {
            if (news[ni].resource_key.empty()) continue;
            for (size_t oi = 0; oi < olds.size(); ++oi) {
                if (oldUsed[oi]) continue;
                if (olds[oi].slot_key == news[ni].slot_key &&
                    olds[oi].effective_res == news[ni].resource_key) {
                    matchedOldForNew[ni] = oi;
                    oldUsed[oi] = true;
                    break;
                }
            }
        }

        // Pass 2: First unmatched old port with matching resource_key
        for (size_t ni = 0; ni < news.size(); ++ni) {
            if (matchedOldForNew[ni].has_value() || news[ni].resource_key.empty()) continue;
            for (size_t oi = 0; oi < olds.size(); ++oi) {
                if (oldUsed[oi]) continue;
                if (!olds[oi].effective_res.empty() && olds[oi].effective_res == news[ni].resource_key) {
                    matchedOldForNew[ni] = oi;
                    oldUsed[oi] = true;
                    break;
                }
            }
        }

        outPortIds.clear();
        outPortIds.reserve(news.size());
        for (size_t ni = 0; ni < news.size(); ++ni) {
            if (matchedOldForNew[ni].has_value()) {
                const uint64_t pid = olds[*matchedOldForNew[ni]].id;
                reusedPortIds.insert(pid);
                if (Port* p = getPort(pid)) {
                    p->slot_key = news[ni].slot_key;
                    p->resource_key = news[ni].resource_key;
                    p->is_unresolved = false;
                    p->active = true;
                }
                outPortIds.push_back(pid);
                ++result.preserved_ports;

                // Drop any incompatible wires attached to this reused port; update resource_key on kept wires.
                std::vector<uint64_t> incompatibleConnIds;
                for (Connection* c : getConnectionsForPort(pid)) {
                    if (!c) continue;
                    const uint64_t peerPortId = (c->from_port == pid) ? c->to_port : c->from_port;
                    const Port* peer = getPort(peerPortId);
                    const std::string peerRes = (peer && !peer->resource_key.empty())
                        ? peer->resource_key
                        : std::string{};
                    if (!peerRes.empty() && !news[ni].resource_key.empty() && peerRes != news[ni].resource_key) {
                        incompatibleConnIds.push_back(c->id);
                    } else {
                        if (!news[ni].is_input && !news[ni].resource_key.empty()) {
                            c->resource_key = news[ni].resource_key;
                        }
                        ++result.preserved_connections;
                    }
                }
                for (uint64_t cid : incompatibleConnIds) {
                    if (removeConnection(cid)) {
                        ++result.dropped_connections;
                    }
                }
            } else {
                const uint64_t pid = addPort(news[ni].resource_key, node_id, news[ni].slot_key,
                                             findPreassigned(news[ni].slot_key));
                outPortIds.push_back(pid);
            }
        }
    };

    std::vector<uint64_t> finalInputPorts;
    std::vector<uint64_t> finalOutputPorts;
    matchDirection(oldInputs, newInputs, finalInputPorts);
    matchDirection(oldOutputs, newOutputs, finalOutputPorts);

    // Remove unmatched old ports and count their dropped connections
    auto removeUnusedOldPorts = [&](const std::vector<OldPortInfo>& olds) {
        for (const auto& op : olds) {
            if (reusedPortIds.count(op.id) > 0) continue;
            result.dropped_connections += getConnectionsForPort(op.id).size();
            removePort(op.id);
        }
    };
    removeUnusedOldPorts(oldInputs);
    removeUnusedOldPorts(oldOutputs);

    node = getNode(node_id);
    if (!node) return result;
    node->input_ports = std::move(finalInputPorts);
    node->output_ports = std::move(finalOutputPorts);

    evaluateNode(node_id);
    pruneOrphanedRoutingData();
    ++m_topologyGen;

    result.ok = true;
    VLOG(3) << "Replaced recipe on node ID " << node_id << " -> '" << effectiveRecipeKey
            << "' (preserved ports=" << result.preserved_ports
            << ", kept wires=" << result.preserved_connections
            << ", dropped wires=" << result.dropped_connections << ")";
    return result;
}

bool FactoryGraph::changeMachine(uint64_t node_id, const std::string& machine_key,
                                 const std::unordered_map<std::string, uint64_t>& preassigned_port_ids) {
    Node* node = getNode(node_id);
    if (!node || node->is_unresolved || node->isVirtualTerminal()) {
        return false;
    }

    const gamedata::Recipe* recipe = m_gameData->findRecipe(node->selected_recipe_key);
    if (!recipe) {
        return false;
    }

    if (!m_gameData->canMachineRunRecipe(machine_key, node->selected_recipe_key)) {
        return false;
    }

    std::string oldMachineKey = node->machine_key;
    if (m_resolvedGlobalsDirty) {
        refreshResolvedGlobals();
    }
    migrateNodeParams(*node, oldMachineKey, node->selected_recipe_key, machine_key, node->selected_recipe_key);
    node->machine_key = machine_key;
    ++m_topologyGen;

    std::unordered_map<std::string, uint64_t> oldInputBySlot;
    for (uint64_t pid : node->input_ports) {
        if (const Port* p = getPort(pid)) {
            if (!p->slot_key.empty()) oldInputBySlot[p->slot_key] = pid;
        }
    }
    std::unordered_map<std::string, uint64_t> oldOutputBySlot;
    for (uint64_t pid : node->output_ports) {
        if (const Port* p = getPort(pid)) {
            if (!p->slot_key.empty()) oldOutputBySlot[p->slot_key] = pid;
        }
    }

    std::vector<uint64_t> oldAllPorts;
    oldAllPorts.reserve(node->input_ports.size() + node->output_ports.size());
    oldAllPorts.insert(oldAllPorts.end(), node->input_ports.begin(), node->input_ports.end());
    oldAllPorts.insert(oldAllPorts.end(), node->output_ports.begin(), node->output_ports.end());

    auto findPreassigned = [&](const std::string& slotKey) -> std::optional<uint64_t> {
        auto it = preassigned_port_ids.find(slotKey);
        if (it != preassigned_port_ids.end()) return it->second;
        return std::nullopt;
    };

    auto reuseOrAddPort = [&](const std::unordered_map<std::string, uint64_t>& oldBySlot,
                              const std::string& slotKey,
                              const std::string& resourceKey) -> uint64_t {
        auto it = oldBySlot.find(slotKey);
        if (it != oldBySlot.end()) {
            if (Port* existing = getPort(it->second)) {
                existing->is_unresolved = false;
            }
            return it->second;
        }
        return addPort(resourceKey, node_id, slotKey, findPreassigned(slotKey));
    };

    auto appendUnresolvedRecipePorts = [&](const std::vector<uint64_t>& existingIds,
                                           std::string_view requiredPrefix,
                                           std::vector<uint64_t>& target) {
        std::unordered_set<uint64_t> matched(target.begin(), target.end());
        for (uint64_t pid : existingIds) {
            if (matched.count(pid) > 0) continue;
            const Port* p = getPort(pid);
            if (p && p->is_unresolved && p->slot_key.rfind(requiredPrefix, 0) == 0) {
                target.push_back(pid);
            }
        }
    };

    const gamedata::Machine* newMachine = m_gameData->findMachine(machine_key);
    const gamedata::MachineProfile* newProfile =
        newMachine ? m_gameData->findProfile(newMachine->profile) : m_gameData->findProfile("default");

    std::vector<uint64_t> newInputPorts;
    for (size_t i = 0; i < recipe->in.size(); ++i) {
        std::string slotKey = recipe->in[i].slot_key.empty()
                                  ? ("in:" + std::to_string(i))
                                  : recipe->in[i].slot_key;
        newInputPorts.push_back(reuseOrAddPort(oldInputBySlot, slotKey, recipe->in[i].res.value_or("")));
    }

    if (newProfile) {
        for (const auto& ep : newProfile->extra_ports) {
            if (ep.dir == "in") {
                std::string slotKey = ep.slot_key.empty() ? ("xin:" + ep.id) : ep.slot_key;
                newInputPorts.push_back(reuseOrAddPort(oldInputBySlot, slotKey, ep.resource.value_or("")));
            }
        }
    }
    appendUnresolvedRecipePorts(node->input_ports, "in:", newInputPorts);

    std::vector<uint64_t> newOutputPorts;
    for (size_t i = 0; i < recipe->out.size(); ++i) {
        std::string slotKey = recipe->out[i].slot_key.empty()
                                  ? ("out:" + std::to_string(i))
                                  : recipe->out[i].slot_key;
        newOutputPorts.push_back(reuseOrAddPort(oldOutputBySlot, slotKey, recipe->out[i].res.value_or("")));
    }

    if (newProfile) {
        for (const auto& ep : newProfile->extra_ports) {
            if (ep.dir == "out") {
                std::string slotKey = ep.slot_key.empty() ? ("xout:" + ep.id) : ep.slot_key;
                newOutputPorts.push_back(reuseOrAddPort(oldOutputBySlot, slotKey, ep.resource.value_or("")));
            }
        }
    }
    appendUnresolvedRecipePorts(node->output_ports, "out:", newOutputPorts);

    std::unordered_set<uint64_t> keptPortIds(newInputPorts.begin(), newInputPorts.end());
    keptPortIds.insert(newOutputPorts.begin(), newOutputPorts.end());

    node->input_ports = std::move(newInputPorts);
    node->output_ports = std::move(newOutputPorts);

    for (uint64_t oldPid : oldAllPorts) {
        if (keptPortIds.find(oldPid) == keptPortIds.end()) {
            removePort(oldPid);
        }
    }

    evaluateNode(node_id);
    VLOG(3) << "Changed machine to '" << machine_key << "' for node ID: " << node_id;
    return true;
}

const std::vector<Node>& FactoryGraph::getNodes() const {
    return m_nodes;
}

bool FactoryGraph::isValidConnection(uint64_t from_port, uint64_t to_port) {
    Port* from_port_ptr = getPort(from_port);
    Port* to_port_ptr = getPort(to_port);
    if (!from_port_ptr || !to_port_ptr) {
        return false;
    }
    if (!from_port_ptr->active || !to_port_ptr->active) {
        return false;
    }
    if (from_port_ptr->resource_key.empty() || to_port_ptr->resource_key.empty()) {
        return false;
    }
    if (from_port_ptr->resource_key != to_port_ptr->resource_key) {
        return false;
    }
    if (isInputPort(from_port_ptr->id) || !isInputPort(to_port_ptr->id)) {
        return false;
    }
    return true;
}

bool FactoryGraph::connectionExists(uint64_t from_port, uint64_t to_port) const {
    auto range = m_connectionsByPort.equal_range(from_port);
    for (auto it = range.first; it != range.second; ++it) {
        uint64_t conn_id = it->second;
        auto idx_it = m_connectionIdToIndex.find(conn_id);
        if (idx_it == m_connectionIdToIndex.end()) continue;
        const Connection& c = m_connections[idx_it->second];
        if (c.from_port == from_port && c.to_port == to_port) return true;
    }
    return false;
}

const std::vector<Connection>& FactoryGraph::getConnections() const {
    return m_connections;
}

const std::vector<Port>& FactoryGraph::getPorts() const {
    return m_ports;
}

bool FactoryGraph::setPortConstraint(uint64_t port_id, double demand) {
    Port* port = getPort(port_id);
    if (!port) {
        return false;
    }
    const bool hadError = !port->constraint_expr_error.empty();
    const uint64_t ownerNodeId = port->node_id;
    if (!std::isfinite(demand)) {
        port->constraint_expr.clear();
        port->constraint_expr_error.clear();
        port->user_constraint = demand;
        ++m_evalGen;
        if (hadError) {
            evaluateNode(ownerNodeId);
        }
        return true;
    }
    if (demand < 0.0) {
        port->constraint_expr.clear();
        port->constraint_expr_error.clear();
        port->user_constraint = -1.0;
        ++m_evalGen;
        if (hadError) {
            evaluateNode(ownerNodeId);
        }
        return true;
    }
    const double displayInSec =
        toResourceDisplayRateInUnit(port->resource_key, demand, gamedata::RateUnit::PerSecond);
    port->constraint_expr = expr::formatNumberAsFormula(displayInSec);
    port->constraint_expr_unit = gamedata::RateUnit::PerSecond;
    port->constraint_expr_error.clear();
    port->user_constraint = demand;
    ++m_evalGen;
    if (hadError) {
        evaluateNode(ownerNodeId);
    }
    return true;
}

bool FactoryGraph::setPortConstraint(uint64_t port_id, double demand, ConstraintMode mode) {
    if (!setPortConstraint(port_id, demand)) {
        return false;
    }
    if (Port* port = getPort(port_id)) {
        port->constraint_mode = mode;
        ++m_evalGen;
    }
    return true;
}

bool FactoryGraph::setPortConstraintExpr(uint64_t port_id, std::string exprStr, gamedata::RateUnit unit) {
    Port* port = getPort(port_id);
    if (!port) {
        return false;
    }
    const bool hadError = !port->constraint_expr_error.empty();
    const uint64_t ownerNodeId = port->node_id;
    port->constraint_expr = expr::trimMathExpr(exprStr);
    port->constraint_expr_unit = unit;
    recomputePortConstraintCache(*port);
    ++m_evalGen;
    if (hadError || !port->constraint_expr_error.empty()) {
        evaluateNode(ownerNodeId);
    }
    return true;
}

bool FactoryGraph::setPortConstraintExpr(uint64_t port_id, std::string exprStr,
                                         gamedata::RateUnit unit, ConstraintMode mode) {
    if (!setPortConstraintExpr(port_id, std::move(exprStr), unit)) {
        return false;
    }
    if (Port* port = getPort(port_id)) {
        port->constraint_mode = mode;
        ++m_evalGen;
    }
    return true;
}

bool FactoryGraph::setPortConstraintMode(uint64_t port_id, ConstraintMode mode) {
    Port* port = getPort(port_id);
    if (!port) {
        return false;
    }
    port->constraint_mode = mode;
    ++m_evalGen;
    return true;
}

std::string FactoryGraph::getPortConstraintEditExpr(uint64_t port_id) const {
    const Port* port = getPort(port_id);
    if (!port) {
        return {};
    }
    if (port->constraint_expr.empty()) {
        if (port->user_constraint < 0.0 || !std::isfinite(port->user_constraint)) {
            return {};
        }
        return expr::formatNumberAsFormula(
            toResourceDisplayRate(port->resource_key, port->user_constraint));
    }
    if (!port->constraint_expr_error.empty() ||
        m_gameData->isResourceRateInvariant(port->resource_key) ||
        port->constraint_expr_unit == m_rateUnit) {
        return port->constraint_expr;
    }
    const double tps = m_gameData->units.ticks_per_second;
    const double fromMult = gamedata::rateDisplayMultiplier(port->constraint_expr_unit, tps);
    const double toMult = gamedata::rateDisplayMultiplier(m_rateUnit, tps);
    return expr::rewriteScaledExpr(port->constraint_expr, fromMult, toMult);
}

bool FactoryGraph::setNodeMachineConstraint(uint64_t node_id, double machines) {
    Node* node = getNode(node_id);
    if (!node || node->isVirtualTerminal()) {
        return false;
    }
    const bool hadError = !node->machine_constraint_error.empty();
    if (!std::isfinite(machines)) {
        node->machine_constraint_expr.clear();
        node->machine_constraint_error.clear();
        node->machine_constraint = machines;
        ++m_evalGen;
        if (hadError) {
            evaluateNode(node_id);
        }
        return true;
    }
    if (machines < 0.0) {
        node->machine_constraint_expr.clear();
        node->machine_constraint_error.clear();
        node->machine_constraint = -1.0;
        ++m_evalGen;
        if (hadError) {
            evaluateNode(node_id);
        }
        return true;
    }
    node->machine_constraint_expr = expr::formatNumberAsFormula(machines);
    node->machine_constraint_error.clear();
    node->machine_constraint = machines;
    ++m_evalGen;
    if (hadError) {
        evaluateNode(node_id);
    }
    return true;
}

bool FactoryGraph::setNodeMachineConstraint(uint64_t node_id, double machines, ConstraintMode mode) {
    if (!setNodeMachineConstraint(node_id, machines)) {
        return false;
    }
    if (Node* node = getNode(node_id)) {
        node->machine_constraint_mode = mode;
        ++m_evalGen;
    }
    return true;
}

bool FactoryGraph::setNodeMachineConstraintExpr(uint64_t node_id, std::string exprStr) {
    Node* node = getNode(node_id);
    if (!node || node->isVirtualTerminal()) {
        return false;
    }
    const bool hadError = !node->machine_constraint_error.empty();
    node->machine_constraint_expr = expr::trimMathExpr(exprStr);
    recomputeNodeMachineConstraintCache(*node);
    ++m_evalGen;
    if (hadError || !node->machine_constraint_error.empty()) {
        evaluateNode(node_id);
    }
    return true;
}

bool FactoryGraph::setNodeMachineConstraintExpr(uint64_t node_id, std::string exprStr, ConstraintMode mode) {
    if (!setNodeMachineConstraintExpr(node_id, std::move(exprStr))) {
        return false;
    }
    if (Node* node = getNode(node_id)) {
        node->machine_constraint_mode = mode;
        ++m_evalGen;
    }
    return true;
}

bool FactoryGraph::setNodeMachineConstraintMode(uint64_t node_id, ConstraintMode mode) {
    Node* node = getNode(node_id);
    if (!node || node->isVirtualTerminal()) {
        return false;
    }
    node->machine_constraint_mode = mode;
    ++m_evalGen;
    return true;
}

bool FactoryGraph::setNodeMuted(uint64_t node_id, bool muted) {
    Node* node = getNode(node_id);
    if (!node) {
        return false;
    }
    if (node->muted != muted) {
        node->muted = muted;
        const gamedata::NodeEval* eval = getNodeEval(node_id);
        node->size = computeNodeLayout(*node, *m_gameData, NodeDensity::Default, eval).size;
        updateWireStatesForNode(node_id);
        ++m_evalGen;
    }
    return true;
}

bool FactoryGraph::setNodeLocalOnly(uint64_t node_id, bool localOnly) {
    Node* node = getNode(node_id);
    if (!node || !node->isVirtualTerminal()) {
        return false;
    }
    if (node->local_only != localOnly) {
        node->local_only = localOnly;
        ++m_topologyGen;
    }
    return true;
}

uint64_t FactoryGraph::addSubgraph(std::string name,
                                   uint64_t parent_id,
                                   const Vec2& pos,
                                   std::optional<uint64_t> preassigned_id) {
    if (parent_id != kRootSubgraphId && getSubgraph(parent_id) == nullptr) {
        LOG(WARNING) << "Cannot add subgraph '" << name << "': parent subgraph " << parent_id << " does not exist.";
        return kRootSubgraphId;
    }

    uint64_t id = kRootSubgraphId;
    if (preassigned_id.has_value() &&
        *preassigned_id != kRootSubgraphId &&
        m_subgraphIdToIndex.find(*preassigned_id) == m_subgraphIdToIndex.end()) {
        id = *preassigned_id;
        if (id >= m_nextSubgraphId) {
            m_nextSubgraphId = id + 1;
        }
    } else {
        if (m_nextSubgraphId == kRootSubgraphId) {
            m_nextSubgraphId = 1;
        }
        while (m_subgraphIdToIndex.find(m_nextSubgraphId) != m_subgraphIdToIndex.end()) {
            ++m_nextSubgraphId;
        }
        id = m_nextSubgraphId++;
    }

    Subgraph sg;
    sg.id = id;
    sg.name = std::move(name);
    sg.parent_id = parent_id;
    sg.position = pos.isFinite() ? pos : Vec2{0.0f, 0.0f};

    const size_t index = m_subgraphs.size();
    m_subgraphs.push_back(std::move(sg));
    addSubgraphToIndex(id, index);
    ++m_topologyGen;
    VLOG(3) << "Added subgraph: " << m_subgraphs[index].name << " (ID: " << id
            << ", parent: " << parent_id << ")";
    return id;
}

void FactoryGraph::restoreSubgraph(const Subgraph& subgraph) {
    if (subgraph.id == kRootSubgraphId) {
        LOG(ERROR) << "Cannot restore subgraph with reserved Root ID 0.";
        return;
    }

    Subgraph copy = subgraph;
    if (!copy.position.isFinite()) {
        copy.position = Vec2{0.0f, 0.0f};
    }
    if (!copy.camera.scroll.isFinite()) {
        copy.camera.scroll = Vec2{0.0f, 0.0f};
    }
    if (!std::isfinite(copy.camera.zoom) || copy.camera.zoom <= 0.0f) {
        copy.camera.zoom = 1.0f;
    }
    if (copy.icon.kind == SubgraphIconKind::Auto) {
        copy.icon.id.clear();
    }

    if (copy.id >= m_nextSubgraphId) {
        m_nextSubgraphId = copy.id + 1;
    }

    const uint64_t restoredId = copy.id;
    auto it = m_subgraphIdToIndex.find(restoredId);
    const bool wasEffectivelyMuted =
        (it != m_subgraphIdToIndex.end()) ? isSubgraphEffectivelyMuted(restoredId) : false;
    if (it != m_subgraphIdToIndex.end()) {
        m_subgraphs[it->second] = std::move(copy);
    } else {
        const size_t index = m_subgraphs.size();
        m_subgraphs.push_back(std::move(copy));
        addSubgraphToIndex(restoredId, index);
    }

    const bool nowEffectivelyMuted = isSubgraphEffectivelyMuted(restoredId);
    if (wasEffectivelyMuted != nowEffectivelyMuted) {
        updateWireStates();
    }
    ++m_topologyGen;
    VLOG(3) << "Restored subgraph: " << subgraph.name << " (ID: " << subgraph.id << ")";
}

bool FactoryGraph::removeSubgraph(uint64_t subgraph_id) {
    if (subgraph_id == kRootSubgraphId) {
        return false;
    }
    auto map_it = m_subgraphIdToIndex.find(subgraph_id);
    if (map_it == m_subgraphIdToIndex.end()) {
        return false;
    }

    const size_t index = map_it->second;
    const uint64_t fallbackParent = m_subgraphs[index].parent_id;
    const bool wasEffectivelyMuted = isSubgraphEffectivelyMuted(subgraph_id);

    const size_t last_index = m_subgraphs.size() - 1;
    if (index != last_index) {
        std::swap(m_subgraphs[index], m_subgraphs[last_index]);
        const uint64_t swapped_id = m_subgraphs[index].id;
        m_subgraphIdToIndex[swapped_id] = index;
    }

    removeSubgraphFromIndex(subgraph_id);
    m_subgraphs.pop_back();

    if (m_activeSubgraphId == subgraph_id) {
        m_activeSubgraphId = (fallbackParent == kRootSubgraphId || getSubgraph(fallbackParent) != nullptr)
            ? fallbackParent
            : kRootSubgraphId;
    }

    if (wasEffectivelyMuted) {
        updateWireStates();
    }
    ++m_topologyGen;
    VLOG(3) << "Removed subgraph ID: " << subgraph_id;
    return true;
}

Subgraph* FactoryGraph::getSubgraph(uint64_t id) {
    if (id == kRootSubgraphId) {
        return nullptr;
    }
    auto it = m_subgraphIdToIndex.find(id);
    return (it != m_subgraphIdToIndex.end()) ? &m_subgraphs[it->second] : nullptr;
}

const Subgraph* FactoryGraph::getSubgraph(uint64_t id) const {
    if (id == kRootSubgraphId) {
        return nullptr;
    }
    auto it = m_subgraphIdToIndex.find(id);
    return (it != m_subgraphIdToIndex.end()) ? &m_subgraphs[it->second] : nullptr;
}

const std::vector<Subgraph>& FactoryGraph::getSubgraphs() const {
    return m_subgraphs;
}

bool FactoryGraph::setActiveSubgraphId(uint64_t subgraph_id) {
    if (subgraph_id != kRootSubgraphId && getSubgraph(subgraph_id) == nullptr) {
        return false;
    }
    m_activeSubgraphId = subgraph_id;
    return true;
}

bool FactoryGraph::setNodeSubgraph(uint64_t node_id, uint64_t target_subgraph_id) {
    Node* node = getNode(node_id);
    if (!node) {
        return false;
    }
    if (target_subgraph_id != kRootSubgraphId && getSubgraph(target_subgraph_id) == nullptr) {
        return false;
    }
    if (node->subgraph_id != target_subgraph_id) {
        const bool wasMuted = isNodeEffectivelyMuted(node_id);
        node->subgraph_id = target_subgraph_id;
        const bool nowMuted = isNodeEffectivelyMuted(node_id);
        if (wasMuted != nowMuted) {
            updateWireStatesForNode(node_id);
        }
        ++m_topologyGen;
    }
    return true;
}

bool FactoryGraph::setSubgraphParent(uint64_t subgraph_id, uint64_t new_parent_id) {
    Subgraph* sg = getSubgraph(subgraph_id);
    if (!sg) {
        return false;
    }
    if (new_parent_id != kRootSubgraphId && getSubgraph(new_parent_id) == nullptr) {
        return false;
    }
    if (new_parent_id == subgraph_id || isSubgraphDescendantOf(new_parent_id, subgraph_id)) {
        return false;
    }
    if (sg->parent_id != new_parent_id) {
        const bool wasMuted = isSubgraphEffectivelyMuted(subgraph_id);
        sg->parent_id = new_parent_id;
        const bool nowMuted = isSubgraphEffectivelyMuted(subgraph_id);
        if (wasMuted != nowMuted) {
            updateWireStates();
        }
        ++m_topologyGen;
    }
    return true;
}

bool FactoryGraph::setSubgraphPosition(uint64_t subgraph_id, const Vec2& pos) {
    Subgraph* sg = getSubgraph(subgraph_id);
    if (!sg) {
        return false;
    }
    const Vec2 sanitized = pos.isFinite() ? pos : Vec2{0.0f, 0.0f};
    if (sg->position != sanitized) {
        sg->position = sanitized;
        ++m_geometryGen;
    }
    return true;
}

bool FactoryGraph::setSubgraphName(uint64_t subgraph_id, std::string name) {
    Subgraph* sg = getSubgraph(subgraph_id);
    if (!sg) {
        return false;
    }
    if (sg->name != name) {
        sg->name = std::move(name);
        ++m_topologyGen;
    }
    return true;
}

bool FactoryGraph::setSubgraphMuted(uint64_t subgraph_id, bool muted) {
    Subgraph* sg = getSubgraph(subgraph_id);
    if (!sg) {
        return false;
    }
    if (sg->muted != muted) {
        const bool wasEffectivelyMuted = isSubgraphEffectivelyMuted(subgraph_id);
        sg->muted = muted;
        const bool nowEffectivelyMuted = isSubgraphEffectivelyMuted(subgraph_id);
        if (wasEffectivelyMuted != nowEffectivelyMuted) {
            updateWireStates();
        }
        ++m_topologyGen;
    }
    return true;
}

bool FactoryGraph::setSubgraphAccentColor(uint64_t subgraph_id, std::string color) {
    Subgraph* sg = getSubgraph(subgraph_id);
    if (!sg) {
        return false;
    }
    if (sg->accent_color != color) {
        sg->accent_color = std::move(color);
        ++m_geometryGen;
    }
    return true;
}

bool FactoryGraph::setSubgraphIcon(uint64_t subgraph_id, SubgraphIconSpec icon) {
    Subgraph* sg = getSubgraph(subgraph_id);
    if (!sg) {
        return false;
    }
    if (icon.kind == SubgraphIconKind::Auto) {
        icon.id.clear();
    }
    if (sg->icon != icon) {
        sg->icon = std::move(icon);
        ++m_geometryGen;
    }
    return true;
}

bool FactoryGraph::setSubgraphHideUnwiredPins(uint64_t subgraph_id, bool hide) {
    Subgraph* sg = getSubgraph(subgraph_id);
    if (!sg) {
        return false;
    }
    if (sg->hide_unwired_pins != hide) {
        sg->hide_unwired_pins = hide;
        ++m_topologyGen;
    }
    return true;
}

bool FactoryGraph::setSubgraphCamera(uint64_t subgraph_id, const SubgraphCamera& cam) {
    Subgraph* sg = getSubgraph(subgraph_id);
    if (!sg) {
        return false;
    }
    SubgraphCamera sanitized = cam;
    if (!sanitized.scroll.isFinite()) {
        sanitized.scroll = Vec2{0.0f, 0.0f};
    }
    if (!std::isfinite(sanitized.zoom) || sanitized.zoom <= 0.0f) {
        sanitized.zoom = 1.0f;
    }
    sg->camera = sanitized;
    return true;
}

bool FactoryGraph::setSubgraphPortalPosition(uint64_t subgraph_id, uint64_t peer_port_id, const Vec2& pos) {
    Subgraph* sg = getSubgraph(subgraph_id);
    if (!sg) {
        return false;
    }
    const Vec2 sanitized = pos.isFinite() ? pos : Vec2{0.0f, 0.0f};
    auto it = sg->portal_positions.find(peer_port_id);
    if (it == sg->portal_positions.end() || it->second != sanitized) {
        sg->portal_positions[peer_port_id] = sanitized;
        ++m_geometryGen;
    }
    return true;
}

bool FactoryGraph::eraseSubgraphPortalPosition(uint64_t subgraph_id, uint64_t peer_port_id) {
    Subgraph* sg = getSubgraph(subgraph_id);
    if (!sg) {
        return false;
    }
    if (sg->portal_positions.erase(peer_port_id) > 0) {
        ++m_geometryGen;
        return true;
    }
    return false;
}

const CrossingWaypointData* FactoryGraph::getCrossingWaypoints(const CrossingWaypointKey& key) const {
    auto it = m_crossingWaypoints.find(key);
    return (it != m_crossingWaypoints.end()) ? &it->second : nullptr;
}

const std::unordered_map<CrossingWaypointKey, CrossingWaypointData>& FactoryGraph::getAllCrossingWaypoints() const {
    return m_crossingWaypoints;
}

void FactoryGraph::setCrossingWaypoints(const CrossingWaypointKey& key, CrossingWaypointData data) {
    CrossingWaypointData sanitized = sanitizeCrossingWaypointData(std::move(data));
    if (sanitized.waypoints.empty()) {
        if (m_crossingWaypoints.erase(key) > 0) {
            ++m_geometryGen;
        }
        return;
    }
    m_crossingWaypoints[key] = std::move(sanitized);
    ++m_geometryGen;
}

bool FactoryGraph::clearCrossingWaypoints(const CrossingWaypointKey& key) {
    if (m_crossingWaypoints.erase(key) > 0) {
        ++m_geometryGen;
        return true;
    }
    return false;
}

void FactoryGraph::pruneOrphanedRoutingData() {
    std::unordered_map<uint64_t, std::unordered_set<uint64_t>> validPortalsBySubgraph;
    std::unordered_set<CrossingWaypointKey> validCrossingKeys;

    for (const Connection& conn : m_connections) {
        const Port* fromPort = getPort(conn.from_port);
        const Port* toPort = getPort(conn.to_port);
        if (!fromPort || !toPort) continue;
        const Node* fromNode = getNode(fromPort->node_id);
        const Node* toNode = getNode(toPort->node_id);
        if (!fromNode || !toNode) continue;

        if (fromNode->subgraph_id == toNode->subgraph_id) {
            continue;
        }

        const std::vector<uint64_t> fromChain = getSubgraphPath(fromNode->subgraph_id);
        const std::vector<uint64_t> toChain = getSubgraphPath(toNode->subgraph_id);
        size_t lcaIdx = 0;
        const size_t minLen = std::min(fromChain.size(), toChain.size());
        while (lcaIdx + 1 < minLen && fromChain[lcaIdx + 1] == toChain[lcaIdx + 1]) {
            ++lcaIdx;
        }

        // Crossing link on the LCA canvas
        {
            VisualEndpointKey lcaFrom = (lcaIdx + 1 == fromChain.size())
                ? VisualEndpointKey{VisualEndpointKind::RealPort, fromPort->id, "", true}
                : VisualEndpointKey{VisualEndpointKind::SubgraphProxyPin, fromChain[lcaIdx + 1], fromPort->resource_key, true};
            VisualEndpointKey lcaTo = (lcaIdx + 1 == toChain.size())
                ? VisualEndpointKey{VisualEndpointKind::RealPort, toPort->id, "", false}
                : VisualEndpointKey{VisualEndpointKind::SubgraphProxyPin, toChain[lcaIdx + 1], toPort->resource_key, false};
            validCrossingKeys.insert(CrossingWaypointKey{fromChain[lcaIdx], std::move(lcaFrom), std::move(lcaTo)});
        }

        // Strict descendant canvases on the source branch (outgoing portals to toPort)
        for (size_t k = lcaIdx + 1; k < fromChain.size(); ++k) {
            const uint64_t canvasSg = fromChain[k];
            validPortalsBySubgraph[canvasSg].insert(toPort->id);
            VisualEndpointKey fromEp = (k + 1 == fromChain.size())
                ? VisualEndpointKey{VisualEndpointKind::RealPort, fromPort->id, "", true}
                : VisualEndpointKey{VisualEndpointKind::SubgraphProxyPin, fromChain[k + 1], fromPort->resource_key, true};
            VisualEndpointKey toEp{VisualEndpointKind::BoundaryPortal, toPort->id, "", false};
            validCrossingKeys.insert(CrossingWaypointKey{canvasSg, std::move(fromEp), std::move(toEp)});
        }

        // Strict descendant canvases on the target branch (incoming portals from fromPort)
        for (size_t k = lcaIdx + 1; k < toChain.size(); ++k) {
            const uint64_t canvasSg = toChain[k];
            validPortalsBySubgraph[canvasSg].insert(fromPort->id);
            VisualEndpointKey fromEp{VisualEndpointKind::BoundaryPortal, fromPort->id, "", true};
            VisualEndpointKey toEp = (k + 1 == toChain.size())
                ? VisualEndpointKey{VisualEndpointKind::RealPort, toPort->id, "", false}
                : VisualEndpointKey{VisualEndpointKind::SubgraphProxyPin, toChain[k + 1], toPort->resource_key, false};
            validCrossingKeys.insert(CrossingWaypointKey{canvasSg, std::move(fromEp), std::move(toEp)});
        }
    }

    bool prunedAny = false;

    for (Subgraph& sg : m_subgraphs) {
        if (sg.portal_positions.empty()) continue;
        const auto validIt = validPortalsBySubgraph.find(sg.id);
        if (validIt == validPortalsBySubgraph.end()) {
            sg.portal_positions.clear();
            prunedAny = true;
            continue;
        }
        const auto& validPorts = validIt->second;
        for (auto it = sg.portal_positions.begin(); it != sg.portal_positions.end(); ) {
            if (validPorts.find(it->first) == validPorts.end()) {
                it = sg.portal_positions.erase(it);
                prunedAny = true;
            } else {
                ++it;
            }
        }
    }

    for (auto it = m_crossingWaypoints.begin(); it != m_crossingWaypoints.end(); ) {
        if (validCrossingKeys.find(it->first) == validCrossingKeys.end()) {
            it = m_crossingWaypoints.erase(it);
            prunedAny = true;
        } else {
            ++it;
        }
    }

    if (prunedAny) {
        ++m_geometryGen;
    }
}

bool FactoryGraph::isSubgraphEffectivelyMuted(uint64_t subgraph_id) const {
    return getEffectiveMutingAncestor(subgraph_id).has_value();
}

bool FactoryGraph::isNodeEffectivelyMuted(uint64_t node_id) const {
    const Node* node = getNode(node_id);
    if (!node) {
        return false;
    }
    return node->muted || isSubgraphEffectivelyMuted(node->subgraph_id);
}

std::optional<uint64_t> FactoryGraph::getEffectiveMutingAncestor(uint64_t subgraph_id) const {
    uint64_t cur = subgraph_id;
    const size_t maxSteps = m_subgraphs.size() + 1;
    for (size_t step = 0; cur != kRootSubgraphId && step < maxSteps; ++step) {
        const Subgraph* sg = getSubgraph(cur);
        if (!sg) {
            break;
        }
        if (sg->muted) {
            return cur;
        }
        cur = sg->parent_id;
    }
    return std::nullopt;
}

bool FactoryGraph::isSubgraphDescendantOf(uint64_t candidate_id, uint64_t ancestor_id) const {
    if (candidate_id == ancestor_id) {
        return candidate_id == kRootSubgraphId || getSubgraph(candidate_id) != nullptr;
    }
    uint64_t cur = candidate_id;
    const size_t maxSteps = m_subgraphs.size() + 1;
    for (size_t step = 0; cur != kRootSubgraphId && step < maxSteps; ++step) {
        const Subgraph* sg = getSubgraph(cur);
        if (!sg) {
            return false;
        }
        if (sg->parent_id == ancestor_id) {
            return true;
        }
        cur = sg->parent_id;
    }
    return false;
}

bool FactoryGraph::isNodeInSubgraphSubtree(uint64_t node_id, uint64_t subgraph_id) const {
    const Node* node = getNode(node_id);
    if (!node) {
        return false;
    }
    if (subgraph_id == kRootSubgraphId) {
        return true;
    }
    return isSubgraphDescendantOf(node->subgraph_id, subgraph_id);
}

std::vector<uint64_t> FactoryGraph::getSubgraphPath(uint64_t subgraph_id) const {
    if (subgraph_id == kRootSubgraphId || getSubgraph(subgraph_id) == nullptr) {
        return {kRootSubgraphId};
    }

    std::vector<uint64_t> reversedPath;
    std::unordered_set<uint64_t> visited;
    uint64_t cur = subgraph_id;
    const size_t maxSteps = m_subgraphs.size() + 1;
    for (size_t step = 0; cur != kRootSubgraphId && step < maxSteps; ++step) {
        if (!visited.insert(cur).second) {
            break;
        }
        const Subgraph* sg = getSubgraph(cur);
        if (!sg) {
            break;
        }
        reversedPath.push_back(cur);
        cur = sg->parent_id;
    }
    reversedPath.push_back(kRootSubgraphId);
    std::reverse(reversedPath.begin(), reversedPath.end());
    return reversedPath;
}

std::string FactoryGraph::formatSubgraphPath(uint64_t subgraph_id, std::string_view sep) const {
    if (subgraph_id == kRootSubgraphId) {
        return {};
    }
    const std::vector<uint64_t> path = getSubgraphPath(subgraph_id);
    std::string out;
    for (size_t i = 1; i < path.size(); ++i) {
        const Subgraph* sg = getSubgraph(path[i]);
        if (!sg) continue;
        if (!out.empty()) {
            out.append(sep);
        }
        out += sg->name.empty() ? ("Subgraph #" + std::to_string(sg->id)) : sg->name;
    }
    return out;
}

std::vector<uint64_t> FactoryGraph::collectSubgraphDescendantNodes(uint64_t subgraph_id) const {
    std::vector<uint64_t> out;
    if (subgraph_id == kRootSubgraphId) {
        out.reserve(m_nodes.size());
        for (const Node& n : m_nodes) {
            out.push_back(n.id);
        }
    } else {
        if (getSubgraph(subgraph_id) == nullptr) {
            return out;
        }
        const std::vector<uint64_t> descSgs = collectSubgraphDescendantSubgraphs(subgraph_id);
        std::unordered_set<uint64_t> subtreeSgs;
        subtreeSgs.reserve(descSgs.size() + 1);
        subtreeSgs.insert(subgraph_id);
        subtreeSgs.insert(descSgs.begin(), descSgs.end());
        for (const Node& n : m_nodes) {
            if (subtreeSgs.find(n.subgraph_id) != subtreeSgs.end()) {
                out.push_back(n.id);
            }
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}

std::vector<uint64_t> FactoryGraph::collectSubgraphDescendantSubgraphs(uint64_t subgraph_id) const {
    std::vector<uint64_t> out;
    if (subgraph_id != kRootSubgraphId && getSubgraph(subgraph_id) == nullptr) {
        return out;
    }

    std::unordered_map<uint64_t, std::vector<uint64_t>> childrenByParent;
    childrenByParent.reserve(m_subgraphs.size());
    for (const Subgraph& sg : m_subgraphs) {
        childrenByParent[sg.parent_id].push_back(sg.id);
    }
    for (auto& [_, children] : childrenByParent) {
        std::sort(children.begin(), children.end());
    }

    std::queue<uint64_t> q;
    std::unordered_set<uint64_t> visited;
    visited.insert(subgraph_id);
    q.push(subgraph_id);

    while (!q.empty()) {
        const uint64_t cur = q.front();
        q.pop();
        auto it = childrenByParent.find(cur);
        if (it == childrenByParent.end()) continue;
        for (uint64_t childId : it->second) {
            if (visited.insert(childId).second) {
                out.push_back(childId);
                q.push(childId);
            }
        }
    }

    return out;
}

std::vector<uint64_t> FactoryGraph::getDirectChildNodes(uint64_t subgraph_id) const {
    std::vector<uint64_t> out;
    for (const Node& n : m_nodes) {
        if (n.subgraph_id == subgraph_id) {
            out.push_back(n.id);
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}

std::vector<uint64_t> FactoryGraph::getDirectChildSubgraphs(uint64_t subgraph_id) const {
    std::vector<uint64_t> out;
    for (const Subgraph& sg : m_subgraphs) {
        if (sg.parent_id == subgraph_id) {
            out.push_back(sg.id);
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}

std::vector<FormulaProblem> FactoryGraph::collectFormulaProblems() const {
    std::vector<FormulaProblem> problems;

    // 1. Project globals (sorted by global ID for deterministic ordering)
    std::vector<std::string> globalIds;
    globalIds.reserve(m_globalExprErrors.size());
    for (const auto& [gid, _] : m_globalExprErrors) {
        globalIds.push_back(gid);
    }
    std::sort(globalIds.begin(), globalIds.end());
    for (const std::string& gid : globalIds) {
        const std::string exprStr = m_globalExprs.contains(gid) ? m_globalExprs.at(gid) : "";
        const std::string& err = m_globalExprErrors.at(gid);
        problems.push_back(FormulaProblem{
            FormulaProblem::TargetKind::ProjectGlobal,
            static_cast<uint64_t>(-1),
            static_cast<uint64_t>(-1),
            gid,
            exprStr,
            err,
            "INVALID FORMULA: global '" + gid + "' ('" + exprStr + "'): " + err
        });
    }

    // 2. Nodes sorted by ID
    std::vector<const Node*> sortedNodes;
    sortedNodes.reserve(m_nodes.size());
    for (const auto& n : m_nodes) {
        sortedNodes.push_back(&n);
    }
    std::sort(sortedNodes.begin(), sortedNodes.end(),
              [](const Node* a, const Node* b) { return a->id < b->id; });

    for (const Node* node : sortedNodes) {
        if (!node->machine_constraint_error.empty()) {
            problems.push_back(FormulaProblem{
                FormulaProblem::TargetKind::NodeMachineConstraint,
                node->id,
                static_cast<uint64_t>(-1),
                "machine_constraint",
                node->machine_constraint_expr,
                node->machine_constraint_error,
                "INVALID FORMULA: node '" + node->name + "' machine constraint ('" +
                    node->machine_constraint_expr + "'): " + node->machine_constraint_error
            });
        }

        std::vector<std::string> paramIds;
        paramIds.reserve(node->param_expr_errors.size());
        for (const auto& [pid, _] : node->param_expr_errors) {
            paramIds.push_back(pid);
        }
        std::sort(paramIds.begin(), paramIds.end());
        for (const std::string& pid : paramIds) {
            const std::string exprStr = node->param_exprs.contains(pid) ? node->param_exprs.at(pid) : "";
            const std::string& err = node->param_expr_errors.at(pid);
            problems.push_back(FormulaProblem{
                FormulaProblem::TargetKind::NodeParam,
                node->id,
                static_cast<uint64_t>(-1),
                pid,
                exprStr,
                err,
                "INVALID FORMULA: node '" + node->name + "' param '" + pid + "' ('" +
                    exprStr + "'): " + err
            });
        }

        auto checkPortList = [&](const std::vector<uint64_t>& portIds) {
            for (uint64_t pid : portIds) {
                const Port* p = getPort(pid);
                if (!p || p->constraint_expr_error.empty()) continue;
                problems.push_back(FormulaProblem{
                    FormulaProblem::TargetKind::PortConstraint,
                    node->id,
                    p->id,
                    p->slot_key,
                    p->constraint_expr,
                    p->constraint_expr_error,
                    "INVALID FORMULA: node '" + node->name + "' port '" + p->slot_key +
                        "' constraint ('" + p->constraint_expr + "'): " + p->constraint_expr_error
                });
            }
        };
        checkPortList(node->input_ports);
        checkPortList(node->output_ports);
    }

    return problems;
}

bool FactoryGraph::isInputPort(uint64_t port_id) const {
    const Port* port = getPort(port_id);
    const Node* node = port ? getNode(port->node_id) : nullptr;
    return port && node &&
           std::find(node->input_ports.begin(), node->input_ports.end(), port_id) != node->input_ports.end();
}

void FactoryGraph::setMachinePreferred(const std::string& machineKey, bool preferred) {
    auto it = std::remove(m_preferredMachines.begin(), m_preferredMachines.end(), machineKey);
    m_preferredMachines.erase(it, m_preferredMachines.end());

    if (preferred) {
        m_preferredMachines.insert(m_preferredMachines.begin(), machineKey);
        VLOG(3) << "Machine set as preferred (High Priority): " << machineKey;
    }
}

bool FactoryGraph::isMachinePreferred(const std::string& machineKey) const {
    return std::find(m_preferredMachines.begin(), m_preferredMachines.end(), machineKey) !=
           m_preferredMachines.end();
}

std::string FactoryGraph::resolvePreferredMachine(const std::vector<std::string>& allowedMachines) const {
    if (allowedMachines.empty()) return "";

    for (const auto& prefKey : m_preferredMachines) {
        for (const auto& allowed : allowedMachines) {
            if (prefKey == allowed) {
                return prefKey;
            }
        }
    }

    return allowedMachines[0];
}

nlohmann::json FactoryGraph::serialize() const {
    nlohmann::json j;

    j["game"] = {
        {"id", m_gameData->game.id},
        {"data_version", m_gameData->game.data_version}
    };
    j["rate_unit"] = gamedata::rateUnitToString(m_rateUnit);
    j["display_precision"] = numfmt::displayPrecisionToString(m_displayPrecision);

    nlohmann::json globalsJson = nlohmann::json::object();
    for (const auto& [k, v] : m_globals) {
        const gamedata::ParameterDef* gdef = m_gameData->findGlobal(k);
        if (gdef &&
            (gdef->type == gamedata::ParameterType::Number || gdef->type == gamedata::ParameterType::Int)) {
            if (auto eit = m_globalExprs.find(k); eit != m_globalExprs.end() && !eit->second.empty()) {
                globalsJson[k] = eit->second;
            } else if (v.isNumber() && std::isfinite(v.asNumber())) {
                globalsJson[k] = expr::formatNumberAsFormula(
                    v.asNumber(), gdef->type == gamedata::ParameterType::Int);
            } else {
                globalsJson[k] = v.toJson();
            }
        } else {
            globalsJson[k] = v.toJson();
        }
    }
    for (const auto& [k, exprStr] : m_globalExprs) {
        if (!globalsJson.contains(k) && !exprStr.empty()) {
            globalsJson[k] = exprStr;
        }
    }
    if (m_unresolvedGlobals.is_object()) {
        for (auto it = m_unresolvedGlobals.begin(); it != m_unresolvedGlobals.end(); ++it) {
            globalsJson[it.key()] = it.value();
        }
    }
    if (m_invalidGlobalRaw.is_object()) {
        for (auto it = m_invalidGlobalRaw.begin(); it != m_invalidGlobalRaw.end(); ++it) {
            globalsJson[it.key()] = it.value();
        }
    }
    j["globals"] = std::move(globalsJson);

    if (!m_subgraphs.empty()) {
        j["active_subgraph_id"] = m_activeSubgraphId;
        j["next_subgraph_id"] = m_nextSubgraphId;

        std::vector<const Subgraph*> sortedSubgraphs;
        sortedSubgraphs.reserve(m_subgraphs.size());
        for (const Subgraph& sg : m_subgraphs) {
            sortedSubgraphs.push_back(&sg);
        }
        std::sort(sortedSubgraphs.begin(), sortedSubgraphs.end(),
                  [](const Subgraph* a, const Subgraph* b) { return a->id < b->id; });

        nlohmann::json sgsJson = nlohmann::json::array();
        for (const Subgraph* sg : sortedSubgraphs) {
            nlohmann::json sgJson = nlohmann::json::object();
            sgJson["id"] = sg->id;
            sgJson["name"] = sg->name;
            sgJson["parent_id"] = sg->parent_id;
            const Vec2 pos = sg->position.isFinite() ? sg->position : Vec2{0.0f, 0.0f};
            sgJson["pos"] = nlohmann::json::array({pos.x, pos.y});
            if (sg->muted) {
                sgJson["muted"] = true;
            }
            if (sg->hide_unwired_pins) {
                sgJson["hide_unwired_pins"] = true;
            }
            if (!sg->accent_color.empty()) {
                sgJson["accent_color"] = sg->accent_color;
            }
            if (sg->icon.kind != SubgraphIconKind::Auto && !sg->icon.id.empty()) {
                sgJson["icon"] = {
                    {"kind", subgraphIconKindToString(sg->icon.kind)},
                    {"id", sg->icon.id}
                };
            }
            if (sg->camera.initialized) {
                const Vec2 scroll = sg->camera.scroll.isFinite() ? sg->camera.scroll : Vec2{0.0f, 0.0f};
                const float zoom = (std::isfinite(sg->camera.zoom) && sg->camera.zoom > 0.0f) ? sg->camera.zoom : 1.0f;
                sgJson["camera"] = {
                    {"scroll", nlohmann::json::array({scroll.x, scroll.y})},
                    {"zoom", zoom}
                };
            }
            if (!sg->portal_positions.empty()) {
                nlohmann::json portalsJson = nlohmann::json::object();
                for (const auto& [peerPortId, portalPos] : sg->portal_positions) {
                    if (portalPos.isFinite()) {
                        portalsJson[std::to_string(peerPortId)] = nlohmann::json::array({portalPos.x, portalPos.y});
                    }
                }
                if (!portalsJson.empty()) {
                    sgJson["portal_positions"] = std::move(portalsJson);
                }
            }
            sgsJson.push_back(std::move(sgJson));
        }
        j["subgraphs"] = std::move(sgsJson);
    }

    j["nodes"] = nlohmann::json::array();
    for (const auto& node : m_nodes) {
        if (node.is_unresolved && node.unresolved_json.is_object() && !node.unresolved_json.empty()) {
            nlohmann::json node_json = node.unresolved_json;
            node_json["id"] = node.id;
            if (node.subgraph_id != kRootSubgraphId) {
                node_json["subgraph_id"] = node.subgraph_id;
            } else {
                node_json.erase("subgraph_id");
            }
            node_json["pos"] = nlohmann::json::array({node.position.x, node.position.y});
            node_json.erase("size");
            if (!node.machine_constraint_expr.empty()) {
                node_json["machine_constraint"] = node.machine_constraint_expr;
            } else {
                node_json.erase("machine_constraint");
            }
            if (node.machine_constraint_mode != ConstraintMode::AUTO) {
                node_json["machine_constraint_mode"] = constraintModeToString(node.machine_constraint_mode);
            } else {
                node_json.erase("machine_constraint_mode");
            }
            if (node.muted) {
                node_json["muted"] = true;
            } else {
                node_json.erase("muted");
            }
            if (node.local_only) {
                node_json["local_only"] = true;
            } else {
                node_json.erase("local_only");
            }
            node_json["port_constraints"] = serializePortConstraints(node);
            nlohmann::json portModes = serializePortConstraintModes(node);
            if (!portModes.empty()) {
                node_json["port_constraint_modes"] = std::move(portModes);
            } else {
                node_json.erase("port_constraint_modes");
            }
            j["nodes"].push_back(std::move(node_json));
            continue;
        }

        if (node.isVirtualTerminal()) {
            nlohmann::json node_json;
            node_json["id"] = node.id;
            if (node.subgraph_id != kRootSubgraphId) {
                node_json["subgraph_id"] = node.subgraph_id;
            }
            node_json["kind"] = nodeKindToString(node.kind);
            node_json["resource"] = node.virtual_resource_key;
            node_json["name"] = node.name;
            node_json["pos"] = nlohmann::json::array({node.position.x, node.position.y});
            if (node.muted) {
                node_json["muted"] = true;
            }
            if (node.local_only) {
                node_json["local_only"] = true;
            }
            nlohmann::json portsJson = nlohmann::json::object();
            for (uint64_t pid : node.input_ports) {
                if (const Port* p = getPort(pid)) {
                    if (!p->slot_key.empty()) {
                        portsJson[p->slot_key] = p->id;
                    }
                }
            }
            for (uint64_t pid : node.output_ports) {
                if (const Port* p = getPort(pid)) {
                    if (!p->slot_key.empty()) {
                        portsJson[p->slot_key] = p->id;
                    }
                }
            }
            node_json["ports"] = std::move(portsJson);
            node_json["port_constraints"] = serializePortConstraints(node);
            nlohmann::json portModes = serializePortConstraintModes(node);
            if (!portModes.empty()) {
                node_json["port_constraint_modes"] = std::move(portModes);
            }
            j["nodes"].push_back(std::move(node_json));
            continue;
        }

        nlohmann::json node_json;
        node_json["id"] = node.id;
        if (node.subgraph_id != kRootSubgraphId) {
            node_json["subgraph_id"] = node.subgraph_id;
        }
        node_json["name"] = node.name;
        node_json["recipe"] = node.selected_recipe_key;
        node_json["machine"] = node.machine_key;
        node_json["pos"] = nlohmann::json::array({node.position.x, node.position.y});
        if (!node.machine_constraint_expr.empty()) {
            node_json["machine_constraint"] = node.machine_constraint_expr;
        } else if (node.machine_constraint >= 0.0 && std::isfinite(node.machine_constraint)) {
            node_json["machine_constraint"] = expr::formatNumberAsFormula(node.machine_constraint);
        }
        if (node.machine_constraint_mode != ConstraintMode::AUTO) {
            node_json["machine_constraint_mode"] = constraintModeToString(node.machine_constraint_mode);
        }
        if (node.muted) {
            node_json["muted"] = true;
        }

        nlohmann::json paramsJson = nlohmann::json::object();
        for (const auto& [k, v] : node.params) {
            const gamedata::ParameterDef* pdef = m_gameData->findParameter(k);
            if (pdef &&
                (pdef->type == gamedata::ParameterType::Number || pdef->type == gamedata::ParameterType::Int)) {
                if (auto eit = node.param_exprs.find(k); eit != node.param_exprs.end() && !eit->second.empty()) {
                    paramsJson[k] = eit->second;
                } else if (v.isNumber() && std::isfinite(v.asNumber())) {
                    paramsJson[k] = expr::formatNumberAsFormula(
                        v.asNumber(), pdef->type == gamedata::ParameterType::Int);
                } else {
                    paramsJson[k] = v.toJson();
                }
            } else {
                paramsJson[k] = v.toJson();
            }
        }
        for (const auto& [k, exprStr] : node.param_exprs) {
            if (!paramsJson.contains(k) && !exprStr.empty()) {
                paramsJson[k] = exprStr;
            }
        }
        if (node.unresolved_params.is_object()) {
            for (auto it = node.unresolved_params.begin(); it != node.unresolved_params.end(); ++it) {
                paramsJson[it.key()] = it.value();
            }
        }
        if (node.invalid_param_raw.is_object()) {
            for (auto it = node.invalid_param_raw.begin(); it != node.invalid_param_raw.end(); ++it) {
                paramsJson[it.key()] = it.value();
            }
        }
        node_json["params"] = std::move(paramsJson);

        nlohmann::json portsJson = nlohmann::json::object();
        for (uint64_t pid : node.input_ports) {
            if (const Port* p = getPort(pid)) {
                if (!p->slot_key.empty()) {
                    portsJson[p->slot_key] = p->id;
                }
            }
        }
        for (uint64_t pid : node.output_ports) {
            if (const Port* p = getPort(pid)) {
                if (!p->slot_key.empty()) {
                    portsJson[p->slot_key] = p->id;
                }
            }
        }
        node_json["ports"] = std::move(portsJson);

        node_json["port_constraints"] = serializePortConstraints(node);
        nlohmann::json portModes = serializePortConstraintModes(node);
        if (!portModes.empty()) {
            node_json["port_constraint_modes"] = std::move(portModes);
        }

        j["nodes"].push_back(std::move(node_json));
    }

    j["connections"] = nlohmann::json::array();
    for (const auto& connection : m_connections) {
        nlohmann::json conn_json;
        conn_json["id"] = connection.id;
        conn_json["from_port"] = connection.from_port;
        conn_json["to_port"] = connection.to_port;
        if (!connection.waypoints.empty()) {
            nlohmann::json wps = nlohmann::json::array();
            std::optional<size_t> serializedLabelIdx;
            for (size_t i = 0; i < connection.waypoints.size(); ++i) {
                const Vec2& wp = connection.waypoints[i];
                if (wp.isFinite()) {
                    if (connection.label_waypoint_index.has_value() &&
                        *connection.label_waypoint_index == i) {
                        serializedLabelIdx = wps.size();
                    }
                    wps.push_back(nlohmann::json::array({wp.x, wp.y}));
                }
            }
            if (!wps.empty()) {
                conn_json["waypoints"] = std::move(wps);
                if (serializedLabelIdx.has_value()) {
                    conn_json["label_waypoint"] = *serializedLabelIdx;
                }
            }
        }
        j["connections"].push_back(std::move(conn_json));
    }

    if (!m_subgraphs.empty() && !m_crossingWaypoints.empty()) {
        std::vector<std::pair<const CrossingWaypointKey*, const CrossingWaypointData*>> sortedCw;
        sortedCw.reserve(m_crossingWaypoints.size());
        for (const auto& [k, v] : m_crossingWaypoints) {
            sortedCw.emplace_back(&k, &v);
        }
        std::sort(sortedCw.begin(), sortedCw.end(),
                  [](const auto& a, const auto& b) { return crossingWaypointKeyLess(*a.first, *b.first); });

        nlohmann::json cwJson = nlohmann::json::array();
        for (const auto& [keyPtr, dataPtr] : sortedCw) {
            nlohmann::json wps = nlohmann::json::array();
            std::optional<size_t> serializedLabelIdx;
            for (size_t i = 0; i < dataPtr->waypoints.size(); ++i) {
                const Vec2& wp = dataPtr->waypoints[i];
                if (wp.isFinite()) {
                    if (dataPtr->label_waypoint_index.has_value() && *dataPtr->label_waypoint_index == i) {
                        serializedLabelIdx = wps.size();
                    }
                    wps.push_back(nlohmann::json::array({wp.x, wp.y}));
                }
            }
            if (wps.empty()) continue;

            nlohmann::json entry = nlohmann::json::object();
            entry["canvas"] = keyPtr->canvas_subgraph_id;
            entry["from"] = serializeVisualEndpointKey(keyPtr->from, true);
            entry["to"] = serializeVisualEndpointKey(keyPtr->to, false);
            entry["waypoints"] = std::move(wps);
            if (serializedLabelIdx.has_value()) {
                entry["label_waypoint"] = *serializedLabelIdx;
            }
            cwJson.push_back(std::move(entry));
        }
        if (!cwJson.empty()) {
            j["crossing_waypoints"] = std::move(cwJson);
        }
    }

    j["preferred_machines"] = m_preferredMachines;
    j["next_node_id"] = m_nextNodeId;
    j["next_port_id"] = m_nextPortId;
    j["next_connection_id"] = m_nextConnectionId;
    VLOG(3) << "Serialized FactoryGraph.";
    return j;
}

nlohmann::json FactoryGraph::serializePortConstraints(const Node& node) const {
    nlohmann::json constraints = nlohmann::json::object();

    auto save_constraint = [&](uint64_t port_id) {
        const Port* port = getPort(port_id);
        if (!port) return;
        if (!port->constraint_expr.empty()) {
            constraints[std::to_string(port_id)] = {
                {"expr", port->constraint_expr},
                {"unit", gamedata::rateUnitToString(port->constraint_expr_unit)}
            };
        } else if (port->user_constraint >= 0.0 && std::isfinite(port->user_constraint)) {
            const double displayInSec =
                toResourceDisplayRateInUnit(port->resource_key, port->user_constraint, gamedata::RateUnit::PerSecond);
            constraints[std::to_string(port_id)] = {
                {"expr", expr::formatNumberAsFormula(displayInSec)},
                {"unit", "s"}
            };
        }
    };

    for (uint64_t pid : node.input_ports) save_constraint(pid);
    for (uint64_t pid : node.output_ports) save_constraint(pid);

    return constraints;
}

nlohmann::json FactoryGraph::serializePortConstraintModes(const Node& node) const {
    nlohmann::json modes = nlohmann::json::object();

    auto save_mode = [&](uint64_t port_id) {
        const Port* port = getPort(port_id);
        if (port && port->constraint_mode != ConstraintMode::AUTO) {
            modes[std::to_string(port_id)] = constraintModeToString(port->constraint_mode);
        }
    };

    for (uint64_t pid : node.input_ports) save_mode(pid);
    for (uint64_t pid : node.output_ports) save_mode(pid);

    return modes;
}

bool FactoryGraph::deserialize(const nlohmann::json& j, const GameData& game_data) {
    if (&game_data == m_gameData.get()) {
        return deserialize(j, m_gameData);
    }
    return deserialize(j, makeSharedGameData(game_data));
}

bool FactoryGraph::deserialize(const nlohmann::json& j, std::shared_ptr<const GameData> game_data) {
    std::shared_ptr<const GameData> sharedGameData = ensureSharedGameData(std::move(game_data));

    // §8.2 Check game.id compatibility before mutating state
    if (j.contains("game") && j["game"].is_object()) {
        std::string projGameId = j["game"].value("id", "");
        if (!projGameId.empty() && !sharedGameData->game.id.empty() && projGameId != sharedGameData->game.id) {
            m_lastLoadError = "Project game '" + projGameId +
                              "' does not match loaded game package '" + sharedGameData->game.id + "'.";
            LOG(ERROR) << m_lastLoadError;
            return false;
        }
    }

    clear();
    this->m_gameData = std::move(sharedGameData);
    m_rateUnit = m_gameData->units.default_rate;
    m_displayPrecision = numfmt::DisplayPrecision::Auto;

    if (j.contains("game") && j["game"].is_object()) {
        std::string projVer = j["game"].value("data_version", "");
        if (!projVer.empty() && !m_gameData->game.data_version.empty() &&
            projVer != m_gameData->game.data_version) {
            std::string warnMsg = "Project was saved against game data version '" + projVer +
                                  "' and is being opened with version '" + m_gameData->game.data_version + "'.";
            LOG(WARNING) << warnMsg;
            m_loadWarnings.push_back(std::move(warnMsg));
        }
    }

    if (j.contains("rate_unit") && j["rate_unit"].is_string()) {
        std::string ru = j["rate_unit"].get<std::string>();
        if (auto parsedRu = gamedata::rateUnitFromString(ru)) {
            m_rateUnit = *parsedRu;
        } else if (ru == "per_sec" || ru == "per_second") {
            m_rateUnit = gamedata::RateUnit::PerSecond;
        } else if (ru == "per_min" || ru == "per_minute") {
            m_rateUnit = gamedata::RateUnit::PerMinute;
        } else if (ru == "per_hour") {
            m_rateUnit = gamedata::RateUnit::PerHour;
        }
    }

    if (j.contains("display_precision")) {
        if (j["display_precision"].is_string()) {
            if (auto parsedPrec = numfmt::displayPrecisionFromString(j["display_precision"].get<std::string>())) {
                m_displayPrecision = *parsedPrec;
            }
        } else if (j["display_precision"].is_number_integer()) {
            if (auto parsedPrec = numfmt::displayPrecisionFromInt(j["display_precision"].get<int>())) {
                m_displayPrecision = *parsedPrec;
            }
        }
    }

    if (j.contains("globals") && j["globals"].is_object()) {
        for (auto it = j["globals"].begin(); it != j["globals"].end(); ++it) {
            const std::string& key = it.key();
            const nlohmann::json& val = it.value();
            const gamedata::ParameterDef* gdef = m_gameData->findGlobal(key);
            if (!gdef) {
                m_unresolvedGlobals[key] = val;
                if (!m_warnedUnresolvedParam) {
                    m_warnedUnresolvedParam = true;
                    std::string msg = "Project contains unknown parameter IDs not in the loaded schema; preserved in memory.";
                    LOG(WARNING) << msg;
                    m_loadWarnings.push_back(std::move(msg));
                }
            } else if (gdef->type == gamedata::ParameterType::Number ||
                       gdef->type == gamedata::ParameterType::Int) {
                if (val.is_string()) {
                    const std::string rawExpr = expr::trimMathExpr(val.get<std::string>());
                    if (!rawExpr.empty()) {
                        m_globalExprs[key] = rawExpr;
                        const expr::UserMathEvalResult res = expr::evalUserMathExpr(rawExpr);
                        if (res.ok) {
                            m_globals[key] = gamedata::ParamValue::number(res.value);
                        } else {
                            m_globalExprErrors[key] = res.error;
                            std::string msg = "INVALID FORMULA on global '" + key + "' ('" + rawExpr + "'): " + res.error;
                            LOG(WARNING) << msg;
                            m_loadWarnings.push_back(std::move(msg));
                        }
                    }
                } else if (val.is_number()) {
                    const double d = val.get<double>();
                    if (std::isfinite(d)) {
                        m_globalExprs[key] = expr::formatNumberAsFormula(
                            d, gdef->type == gamedata::ParameterType::Int);
                        m_globals[key] = gamedata::ParamValue::number(d);
                    } else {
                        m_invalidGlobalRaw[key] = val;
                        std::string msg = "Global parameter '" + key + "' failed validation; using schema default.";
                        LOG(WARNING) << msg;
                        m_loadWarnings.push_back(std::move(msg));
                    }
                } else {
                    m_invalidGlobalRaw[key] = val;
                    std::string msg = "Global parameter '" + key + "' failed validation; using schema default.";
                    LOG(WARNING) << msg;
                    m_loadWarnings.push_back(std::move(msg));
                }
            } else {
                auto parsed = gamedata::ParamValue::fromJson(val);
                if (parsed.has_value()) {
                    m_globals[key] = std::move(*parsed);
                } else {
                    m_invalidGlobalRaw[key] = val;
                    std::string msg = "Global parameter '" + key + "' failed validation; using schema default.";
                    LOG(WARNING) << msg;
                    m_loadWarnings.push_back(std::move(msg));
                }
            }
        }
    }

    m_resolvedGlobalsDirty = true;
    refreshResolvedGlobals();
    m_visibilityDirty = true;
    ++m_globalsRevision;
    std::unordered_set<std::string> seenLoadWarnings(m_loadWarnings.begin(), m_loadWarnings.end());
    for (const auto& [gid, msgs] : m_resolvedGlobals.messages_by_global) {
        for (const auto& m : msgs) {
            if (seenLoadWarnings.insert(m.text).second) {
                m_loadWarnings.push_back(m.text);
            }
        }
    }

    if (j.contains("next_node_id") && j["next_node_id"].is_number()) m_nextNodeId = j.value("next_node_id", 0ULL);
    if (j.contains("next_connection_id") && j["next_connection_id"].is_number()) m_nextConnectionId = j.value("next_connection_id", 0ULL);
    if (j.contains("next_port_id") && j["next_port_id"].is_number()) m_nextPortId = j.value("next_port_id", 0ULL);
    if (j.contains("next_subgraph_id")) {
        if (auto nextSgId = parseNonNegativeUint64(j["next_subgraph_id"]); nextSgId.has_value()) {
            m_nextSubgraphId = std::max<uint64_t>(1, *nextSgId);
        }
    }

    if (j.contains("preferred_machines") && j["preferred_machines"].is_array()) {
        m_preferredMachines = j["preferred_machines"].get<std::vector<std::string>>();
    }

    deserializeSubgraphs(j);

    if (j.contains("active_subgraph_id")) {
        const auto parsedActive = parseNonNegativeUint64(j["active_subgraph_id"]);
        if (parsedActive.has_value() &&
            (*parsedActive == kRootSubgraphId || getSubgraph(*parsedActive) != nullptr)) {
            m_activeSubgraphId = *parsedActive;
        } else {
            m_activeSubgraphId = kRootSubgraphId;
            std::string warnMsg = "Saved active_subgraph_id is invalid or missing; reset to Root.";
            LOG(WARNING) << warnMsg;
            m_loadWarnings.push_back(std::move(warnMsg));
        }
    }

    if (j.contains("nodes") && j["nodes"].is_array()) {
        for (const auto& node_json : j["nodes"]) {
            deserializeNode(node_json, *m_gameData);
        }
    }

    if (j.contains("connections") && j["connections"].is_array()) {
        for (const auto& conn_json : j["connections"]) {
            deserializeConnection(conn_json);
        }
    }

    evaluateAllNodes();
    deserializeCrossingWaypoints(j);
    pruneOrphanedRoutingData();
    ++m_evalGen;
    ++m_topologyGen;

    VLOG(3) << "Deserialized FactoryGraph.";
    return true;
}

void FactoryGraph::deserializeSubgraphs(const nlohmann::json& j) {
    if (!j.contains("subgraphs") || !j["subgraphs"].is_array()) {
        return;
    }

    for (const auto& sgJson : j["subgraphs"]) {
        if (!sgJson.is_object()) {
            std::string warnMsg = "Skipping malformed non-object entry in 'subgraphs'.";
            LOG(WARNING) << warnMsg;
            m_loadWarnings.push_back(std::move(warnMsg));
            continue;
        }

        const auto parsedId = sgJson.contains("id") ? parseNonNegativeUint64(sgJson["id"]) : std::nullopt;
        if (!parsedId.has_value() || *parsedId == kRootSubgraphId) {
            std::string warnMsg = "Skipping subgraph entry with missing, invalid, or reserved ID 0.";
            LOG(WARNING) << warnMsg;
            m_loadWarnings.push_back(std::move(warnMsg));
            continue;
        }

        const uint64_t sgId = *parsedId;
        if (m_subgraphIdToIndex.find(sgId) != m_subgraphIdToIndex.end()) {
            std::string warnMsg = "Skipping duplicate subgraph ID " + std::to_string(sgId) + ".";
            LOG(WARNING) << warnMsg;
            m_loadWarnings.push_back(std::move(warnMsg));
            continue;
        }

        Subgraph sg;
        sg.id = sgId;
        if (sgJson.contains("name") && sgJson["name"].is_string()) {
            sg.name = sgJson["name"].get<std::string>();
        }
        if (sgJson.contains("parent_id")) {
            if (auto parentId = parseNonNegativeUint64(sgJson["parent_id"]); parentId.has_value()) {
                sg.parent_id = *parentId;
            } else {
                sg.parent_id = kRootSubgraphId;
                std::string warnMsg = "Subgraph " + std::to_string(sgId) +
                                      " has invalid parent_id; re-parented to Root.";
                LOG(WARNING) << warnMsg;
                m_loadWarnings.push_back(std::move(warnMsg));
            }
        }
        if (sgJson.contains("pos") && sgJson["pos"].is_array() && sgJson["pos"].size() >= 2 &&
            sgJson["pos"][0].is_number() && sgJson["pos"][1].is_number()) {
            const float x = sgJson["pos"][0].get<float>();
            const float y = sgJson["pos"][1].get<float>();
            if (std::isfinite(x) && std::isfinite(y)) {
                sg.position = Vec2{x, y};
            }
        }
        if (sgJson.contains("muted") && sgJson["muted"].is_boolean()) {
            sg.muted = sgJson["muted"].get<bool>();
        }
        if (sgJson.contains("hide_unwired_pins") && sgJson["hide_unwired_pins"].is_boolean()) {
            sg.hide_unwired_pins = sgJson["hide_unwired_pins"].get<bool>();
        }
        if (sgJson.contains("accent_color") && sgJson["accent_color"].is_string()) {
            sg.accent_color = sgJson["accent_color"].get<std::string>();
        }
        if (sgJson.contains("icon") && sgJson["icon"].is_object()) {
            const auto& iconJson = sgJson["icon"];
            const SubgraphIconKind kind = (iconJson.contains("kind") && iconJson["kind"].is_string())
                ? subgraphIconKindFromString(iconJson["kind"].get<std::string>())
                : SubgraphIconKind::Auto;
            if (kind != SubgraphIconKind::Auto && iconJson.contains("id") && iconJson["id"].is_string()) {
                std::string rawIconId = iconJson["id"].get<std::string>();
                if (!rawIconId.empty()) {
                    if (kind == SubgraphIconKind::Resource) {
                        const std::string resolved = m_gameData->resolveResourceId(rawIconId);
                        sg.icon = SubgraphIconSpec{kind, resolved.empty() ? rawIconId : resolved};
                    } else if (kind == SubgraphIconKind::Machine) {
                        const std::string resolved = m_gameData->resolveMachineId(rawIconId);
                        sg.icon = SubgraphIconSpec{kind, resolved.empty() ? rawIconId : resolved};
                    }
                }
            }
        }
        if (sgJson.contains("camera") && sgJson["camera"].is_object()) {
            const auto& camJson = sgJson["camera"];
            sg.camera.initialized = (camJson.contains("initialized") && camJson["initialized"].is_boolean())
                ? camJson["initialized"].get<bool>()
                : true;
            if (camJson.contains("scroll") && camJson["scroll"].is_array() && camJson["scroll"].size() >= 2 &&
                camJson["scroll"][0].is_number() && camJson["scroll"][1].is_number()) {
                const float sx = camJson["scroll"][0].get<float>();
                const float sy = camJson["scroll"][1].get<float>();
                if (std::isfinite(sx) && std::isfinite(sy)) {
                    sg.camera.scroll = Vec2{sx, sy};
                }
            }
            if (camJson.contains("zoom") && camJson["zoom"].is_number()) {
                const float z = camJson["zoom"].get<float>();
                if (std::isfinite(z) && z > 0.0f) {
                    sg.camera.zoom = z;
                }
            }
        }
        if (sgJson.contains("portal_positions") && sgJson["portal_positions"].is_object()) {
            for (auto it = sgJson["portal_positions"].begin(); it != sgJson["portal_positions"].end(); ++it) {
                const auto peerPortId = parseStrictUint64Key(it.key());
                if (!peerPortId.has_value()) {
                    LOG(WARNING) << "Skipping invalid portal_positions key '" << it.key()
                                 << "' on subgraph " << sgId;
                    continue;
                }
                const auto& posArr = it.value();
                if (posArr.is_array() && posArr.size() >= 2 &&
                    posArr[0].is_number() && posArr[1].is_number()) {
                    const float px = posArr[0].get<float>();
                    const float py = posArr[1].get<float>();
                    if (std::isfinite(px) && std::isfinite(py)) {
                        sg.portal_positions[*peerPortId] = Vec2{px, py};
                    }
                }
            }
        }

        if (sgId >= m_nextSubgraphId) {
            m_nextSubgraphId = sgId + 1;
        }
        const size_t idx = m_subgraphs.size();
        m_subgraphs.push_back(std::move(sg));
        addSubgraphToIndex(sgId, idx);
    }

    // 2. Orphan parent_id recovery
    for (Subgraph& sg : m_subgraphs) {
        if (sg.parent_id != kRootSubgraphId && getSubgraph(sg.parent_id) == nullptr) {
            std::string warnMsg = "Subgraph " + std::to_string(sg.id) + " ('" + sg.name +
                                  "') references missing parent subgraph " + std::to_string(sg.parent_id) +
                                  "; re-parented to Root.";
            LOG(WARNING) << warnMsg;
            m_loadWarnings.push_back(std::move(warnMsg));
            sg.parent_id = kRootSubgraphId;
        }
    }

    // 3. Cycle detection & recovery via 3-color DFS (sorted by ID for deterministic cycle breaking)
    std::vector<uint64_t> sortedIds;
    sortedIds.reserve(m_subgraphs.size());
    for (const Subgraph& sg : m_subgraphs) {
        sortedIds.push_back(sg.id);
    }
    std::sort(sortedIds.begin(), sortedIds.end());

    // 0 = unvisited, 1 = visiting, 2 = verified acyclic
    std::unordered_map<uint64_t, uint8_t> color;
    color.reserve(m_subgraphs.size());
    for (uint64_t startId : sortedIds) {
        if (color[startId] != 0) continue;

        std::vector<uint64_t> chain;
        uint64_t cur = startId;
        while (cur != kRootSubgraphId) {
            const uint8_t c = color[cur];
            if (c == 2) {
                break;
            }
            if (c == 1) {
                const uint64_t offendingId = chain.back();
                if (Subgraph* offending = getSubgraph(offendingId)) {
                    std::string warnMsg = "Cycle detected in subgraph hierarchy involving subgraph " +
                                          std::to_string(offendingId) + " ('" + offending->name +
                                          "'); re-parented to Root.";
                    LOG(WARNING) << warnMsg;
                    m_loadWarnings.push_back(std::move(warnMsg));
                    offending->parent_id = kRootSubgraphId;
                }
                break;
            }
            color[cur] = 1;
            chain.push_back(cur);
            const Subgraph* curSg = getSubgraph(cur);
            cur = curSg ? curSg->parent_id : kRootSubgraphId;
        }
        for (uint64_t visitedId : chain) {
            color[visitedId] = 2;
        }
    }
}

void FactoryGraph::deserializeCrossingWaypoints(const nlohmann::json& j) {
    if (!j.contains("crossing_waypoints") || !j["crossing_waypoints"].is_array()) {
        return;
    }

    for (const auto& entry : j["crossing_waypoints"]) {
        if (!entry.is_object()) {
            LOG(WARNING) << "Skipping malformed non-object entry in 'crossing_waypoints'.";
            continue;
        }
        if (!entry.contains("canvas") || !entry.contains("from") || !entry.contains("to") ||
            !entry.contains("waypoints") || !entry["waypoints"].is_array()) {
            LOG(WARNING) << "Skipping incomplete entry in 'crossing_waypoints'.";
            continue;
        }

        const auto canvasId = parseNonNegativeUint64(entry["canvas"]);
        if (!canvasId.has_value() || (*canvasId != kRootSubgraphId && getSubgraph(*canvasId) == nullptr)) {
            LOG(WARNING) << "Skipping crossing_waypoints entry with unknown canvas subgraph.";
            continue;
        }

        const auto fromEp = deserializeVisualEndpointKey(entry["from"], true, *m_gameData);
        const auto toEp = deserializeVisualEndpointKey(entry["to"], false, *m_gameData);
        if (!fromEp.has_value() || !toEp.has_value()) {
            LOG(WARNING) << "Skipping crossing_waypoints entry with malformed endpoints.";
            continue;
        }

        CrossingWaypointData data;
        for (const auto& wpJson : entry["waypoints"]) {
            if (wpJson.is_array() && wpJson.size() >= 2 &&
                wpJson[0].is_number() && wpJson[1].is_number()) {
                const Vec2 wp{wpJson[0].get<float>(), wpJson[1].get<float>()};
                if (wp.isFinite()) {
                    data.waypoints.push_back(wp);
                }
            } else {
                LOG(WARNING) << "Skipping malformed waypoint in crossing_waypoints.";
            }
        }
        if (data.waypoints.empty()) {
            continue;
        }

        if (entry.contains("label_waypoint")) {
            const auto& lw = entry["label_waypoint"];
            if (lw.is_number_integer()) {
                const int64_t rawIdx = lw.get<int64_t>();
                if (rawIdx >= 0 && static_cast<size_t>(rawIdx) < data.waypoints.size()) {
                    data.label_waypoint_index = static_cast<size_t>(rawIdx);
                } else {
                    LOG(WARNING) << "Ignoring out-of-range label_waypoint " << rawIdx
                                 << " in crossing_waypoints.";
                }
            } else {
                LOG(WARNING) << "Ignoring malformed label_waypoint in crossing_waypoints.";
            }
        }

        CrossingWaypointKey key{*canvasId, *fromEp, *toEp};
        m_crossingWaypoints[std::move(key)] = std::move(data);
    }
}

void FactoryGraph::applyStoredPortConstraints(Port& p, const std::string& originalIdStr,
                                              const nlohmann::json& constraints,
                                              const nlohmann::json& constraintModes) {
    if (constraints.is_object() && constraints.contains(originalIdStr)) {
        const auto& entry = constraints[originalIdStr];
        if (entry.is_object() && entry.contains("expr") && entry["expr"].is_string()) {
            p.constraint_expr = expr::trimMathExpr(entry["expr"].get<std::string>());
            p.constraint_expr_unit = m_rateUnit;
            if (entry.contains("unit") && entry["unit"].is_string()) {
                if (auto parsedUnit = gamedata::rateUnitFromString(entry["unit"].get<std::string>())) {
                    p.constraint_expr_unit = *parsedUnit;
                }
            }
            if (entry.contains("mode") && entry["mode"].is_string()) {
                p.constraint_mode = constraintModeFromString(entry["mode"].get<std::string>());
            }
            recomputePortConstraintCache(p);
            if (!p.constraint_expr_error.empty()) {
                std::string msg = "INVALID FORMULA on port '" + p.slot_key + "' constraint ('" +
                                  p.constraint_expr + "'): " + p.constraint_expr_error;
                LOG(WARNING) << msg;
                m_loadWarnings.push_back(std::move(msg));
            }
        } else if (entry.is_string()) {
            p.constraint_expr = expr::trimMathExpr(entry.get<std::string>());
            p.constraint_expr_unit = m_rateUnit;
            recomputePortConstraintCache(p);
            if (!p.constraint_expr_error.empty()) {
                std::string msg = "INVALID FORMULA on port '" + p.slot_key + "' constraint ('" +
                                  p.constraint_expr + "'): " + p.constraint_expr_error;
                LOG(WARNING) << msg;
                m_loadWarnings.push_back(std::move(msg));
            }
        } else if (entry.is_number()) {
            const double v = entry.get<double>();
            if (std::isfinite(v) && v >= 0.0) {
                const double displayInSec =
                    toResourceDisplayRateInUnit(p.resource_key, v, gamedata::RateUnit::PerSecond);
                p.constraint_expr = expr::formatNumberAsFormula(displayInSec);
                p.constraint_expr_unit = gamedata::RateUnit::PerSecond;
                p.constraint_expr_error.clear();
                p.user_constraint = v;
            }
        } else if (entry.is_object()) {
            if (entry.contains("value") && entry["value"].is_number()) {
                const double v = entry["value"].get<double>();
                if (std::isfinite(v) && v >= 0.0) {
                    const double displayInSec =
                        toResourceDisplayRateInUnit(p.resource_key, v, gamedata::RateUnit::PerSecond);
                    p.constraint_expr = expr::formatNumberAsFormula(displayInSec);
                    p.constraint_expr_unit = gamedata::RateUnit::PerSecond;
                    p.constraint_expr_error.clear();
                    p.user_constraint = v;
                }
            }
            if (entry.contains("mode") && entry["mode"].is_string()) {
                p.constraint_mode = constraintModeFromString(entry["mode"].get<std::string>());
            }
        }
    }
    if (constraintModes.is_object() && constraintModes.contains(originalIdStr) &&
        constraintModes[originalIdStr].is_string()) {
        p.constraint_mode = constraintModeFromString(constraintModes[originalIdStr].get<std::string>());
    }
}

void FactoryGraph::deserializeNode(const nlohmann::json& node_json, const GameData& game_data) {
    uint64_t nodeId = node_json.value("id", static_cast<uint64_t>(-1));
    if (nodeId == static_cast<uint64_t>(-1)) {
        LOG(ERROR) << "Invalid node data in saved graph: missing ID.";
        return;
    }

    if (nodeId >= m_nextNodeId) m_nextNodeId = nodeId + 1;

    bool isV4Format = node_json.contains("recipe") ||
                      (node_json.contains("ports") && node_json["ports"].is_object());

    std::string rawRecipeKey = node_json.contains("recipe")
                                   ? node_json.value("recipe", "")
                                   : node_json.value("selected_recipe_key", "");
    std::string rawMachineKey = node_json.value("machine", "");

    std::string recipeKey = game_data.resolveRecipeId(rawRecipeKey);
    std::string machKey = rawMachineKey.empty() ? "" : game_data.resolveMachineId(rawMachineKey);

    const auto& portConstraints = node_json.value("port_constraints", nlohmann::json::object());
    const auto& portConstraintModes = node_json.value("port_constraint_modes", nlohmann::json::object());

    auto allocateStoredOrNewPortId = [&](std::optional<uint64_t> storedId, std::string& outOrigStr) -> uint64_t {
        if (storedId.has_value()) {
            uint64_t pid = *storedId;
            outOrigStr = std::to_string(pid);
            if (m_portIdToIndex.find(pid) != m_portIdToIndex.end()) {
                LOG(WARNING) << "Duplicate Port ID " << pid << " detected on node " << nodeId
                             << ". Remapping to new ID.";
                pid = m_nextPortId++;
            }
            if (pid >= m_nextPortId) m_nextPortId = pid + 1;
            return pid;
        }
        uint64_t pid = m_nextPortId++;
        outOrigStr.clear();
        return pid;
    };

    auto parseNodePosition = [](const nlohmann::json& nj) -> Vec2 {
        if (nj.contains("pos") && nj["pos"].is_array() && nj["pos"].size() >= 2 &&
            nj["pos"][0].is_number() && nj["pos"][1].is_number()) {
            const float x = nj["pos"][0].get<float>();
            const float y = nj["pos"][1].get<float>();
            if (std::isfinite(x) && std::isfinite(y)) {
                return Vec2{x, y};
            }
        }
        return Vec2{0.0f, 0.0f};
    };

    auto parseNodeSubgraphId = [&](const nlohmann::json& nj) -> uint64_t {
        if (!nj.contains("subgraph_id")) {
            return kRootSubgraphId;
        }
        const auto parsed = parseNonNegativeUint64(nj["subgraph_id"]);
        if (!parsed.has_value()) {
            std::string warnMsg = "Node " + std::to_string(nodeId) +
                                  " has invalid subgraph_id; moved to Root.";
            LOG(WARNING) << warnMsg;
            m_loadWarnings.push_back(std::move(warnMsg));
            return kRootSubgraphId;
        }
        if (*parsed != kRootSubgraphId && getSubgraph(*parsed) == nullptr) {
            std::string warnMsg = "Node " + std::to_string(nodeId) +
                                  " references missing subgraph " + std::to_string(*parsed) +
                                  "; moved to Root.";
            LOG(WARNING) << warnMsg;
            m_loadWarnings.push_back(std::move(warnMsg));
            return kRootSubgraphId;
        }
        return *parsed;
    };

    auto parseNodeMachineConstraintAndMute = [&](Node& targetNode, const nlohmann::json& nj) {
        if (nj.contains("muted") && nj["muted"].is_boolean()) {
            targetNode.muted = nj["muted"].get<bool>();
        }
        if (nj.contains("machine_constraint_mode") && nj["machine_constraint_mode"].is_string()) {
            targetNode.machine_constraint_mode =
                constraintModeFromString(nj["machine_constraint_mode"].get<std::string>());
        }
        if (nj.contains("machine_constraint")) {
            const auto& mc = nj["machine_constraint"];
            if (mc.is_string()) {
                targetNode.machine_constraint_expr = expr::trimMathExpr(mc.get<std::string>());
                recomputeNodeMachineConstraintCache(targetNode);
                if (!targetNode.machine_constraint_error.empty()) {
                    std::string msg = "INVALID FORMULA on node " + std::to_string(nodeId) +
                                      " machine constraint ('" + targetNode.machine_constraint_expr +
                                      "'): " + targetNode.machine_constraint_error;
                    LOG(WARNING) << msg;
                    m_loadWarnings.push_back(std::move(msg));
                }
            } else if (mc.is_number()) {
                const double v = mc.get<double>();
                if (std::isfinite(v) && v >= 0.0) {
                    targetNode.machine_constraint_expr = expr::formatNumberAsFormula(v);
                    targetNode.machine_constraint = v;
                    targetNode.machine_constraint_error.clear();
                }
            }
        }
    };

    // Virtual ResourceSource / ResourceSink terminals (ADD-10, .fpp v2 non-breaking)
    const NodeKind parsedKind = (node_json.contains("kind") && node_json["kind"].is_string())
        ? nodeKindFromString(node_json["kind"].get<std::string>())
        : NodeKind::Recipe;
    if (parsedKind != NodeKind::Recipe) {
        const std::string rawResKey = node_json.value("resource", "");
        const std::string resolvedRes = rawResKey.empty() ? std::string{} : game_data.resolveResourceId(rawResKey);
        const Resource* res = resolvedRes.empty() ? nullptr : game_data.findResource(resolvedRes);

        Node node;
        node.id = nodeId;
        node.subgraph_id = parseNodeSubgraphId(node_json);
        node.kind = parsedKind;
        node.position = parseNodePosition(node_json);
        if (node_json.contains("muted") && node_json["muted"].is_boolean()) {
            node.muted = node_json["muted"].get<bool>();
        }
        if (node_json.contains("local_only") && node_json["local_only"].is_boolean()) {
            node.local_only = node_json["local_only"].get<bool>();
        }

        std::unordered_map<std::string, uint64_t> storedSlotToId;
        if (node_json.contains("ports") && node_json["ports"].is_object()) {
            for (auto it = node_json["ports"].begin(); it != node_json["ports"].end(); ++it) {
                if (it.value().is_number()) {
                    storedSlotToId[it.key()] = it.value().get<uint64_t>();
                }
            }
        }

        const bool isSource = (parsedKind == NodeKind::ResourceSource);
        const std::string expectedSlot = isSource ? "out:0" : "in:0";

        if (res == nullptr) {
            std::string warnMsg = "Virtual terminal node " + std::to_string(nodeId) +
                                  " references unresolved resource '" + rawResKey + "'; preserved in ERROR state.";
            LOG(WARNING) << warnMsg;
            m_loadWarnings.push_back(std::move(warnMsg));

            node.is_unresolved = true;
            node.unresolved_json = node_json;
            node.virtual_resource_key = rawResKey;
            const std::string fallbackLabel = rawResKey.empty() ? "Unresolved" : rawResKey;
            node.name = node_json.value("name", isSource ? (fallbackLabel + " Import") : (fallbackLabel + " Export"));

            if (storedSlotToId.empty()) {
                std::string origIdStr;
                const uint64_t pid = allocateStoredOrNewPortId(std::nullopt, origIdStr);
                Port p(pid, nodeId, "", expectedSlot, 0.0, false, true);
                if (isSource) node.output_ports.push_back(p.id);
                else node.input_ports.push_back(p.id);
                m_ports.push_back(p);
                addPortToIndex(p.id, m_ports.size() - 1);
            } else {
                for (const auto& [slotKey, rawPid] : storedSlotToId) {
                    std::string origIdStr;
                    const uint64_t pid = allocateStoredOrNewPortId(rawPid, origIdStr);
                    Port p(pid, nodeId, "", slotKey, 0.0, false, true);
                    if (!origIdStr.empty()) {
                        applyStoredPortConstraints(p, origIdStr, portConstraints, portConstraintModes);
                    }
                    if (slotKey.rfind("in:", 0) == 0 || slotKey.rfind("xin:", 0) == 0) {
                        node.input_ports.push_back(p.id);
                    } else {
                        node.output_ports.push_back(p.id);
                    }
                    m_ports.push_back(p);
                    addPortToIndex(p.id, m_ports.size() - 1);
                }
            }

            m_nodes.push_back(std::move(node));
            addNodeToIndex(nodeId, m_nodes.size() - 1);
            return;
        }

        node.virtual_resource_key = resolvedRes;
        const std::string resLabel = !res->name.empty() ? res->name : resolvedRes;
        node.name = node_json.value("name", isSource ? (resLabel + " Import") : (resLabel + " Export"));

        std::optional<uint64_t> storedId;
        if (auto it = storedSlotToId.find(expectedSlot); it != storedSlotToId.end()) {
            storedId = it->second;
        }
        std::string origIdStr;
        const uint64_t pid = allocateStoredOrNewPortId(storedId, origIdStr);
        Port p(pid, nodeId, resolvedRes, expectedSlot, 1.0, true, false);
        if (!origIdStr.empty()) {
            applyStoredPortConstraints(p, origIdStr, portConstraints, portConstraintModes);
        }
        if (isSource) {
            node.output_ports.push_back(p.id);
        } else {
            node.input_ports.push_back(p.id);
        }
        m_ports.push_back(p);
        addPortToIndex(p.id, m_ports.size() - 1);

        // Preserve any unexpected stored port slots as unresolved ports
        for (const auto& [slotKey, rawPid] : storedSlotToId) {
            if (slotKey == expectedSlot) continue;
            std::string extraOrig;
            const uint64_t extraPid = allocateStoredOrNewPortId(rawPid, extraOrig);
            Port ep(extraPid, nodeId, "", slotKey, 0.0, false, true);
            if (!extraOrig.empty()) {
                applyStoredPortConstraints(ep, extraOrig, portConstraints, portConstraintModes);
            }
            if (slotKey.rfind("in:", 0) == 0 || slotKey.rfind("xin:", 0) == 0) {
                node.input_ports.push_back(ep.id);
            } else {
                node.output_ports.push_back(ep.id);
            }
            m_ports.push_back(ep);
            addPortToIndex(ep.id, m_ports.size() - 1);
        }

        m_nodes.push_back(std::move(node));
        addNodeToIndex(nodeId, m_nodes.size() - 1);
        return;
    }

    // Unresolved recipe or (in v4 format) explicitly stored machine not found in GamePackage
    bool machineUnresolvedInV4 = isV4Format && !rawMachineKey.empty() && machKey.empty();
    if (recipeKey.empty() || machineUnresolvedInV4) {
        if (!isV4Format && recipeKey.empty()) {
            // Legacy v3 behavior: skip unknown recipe node if not v4 format
            LOG(ERROR) << "Unknown key: " << rawRecipeKey << " (prefix: rec@)";
            return;
        }
        std::string warnMsg = "Node " + std::to_string(nodeId) + " references unresolved recipe '" +
                              rawRecipeKey + "' or machine '" + rawMachineKey + "'; preserved in ERROR state.";
        LOG(WARNING) << warnMsg;
        m_loadWarnings.push_back(std::move(warnMsg));

        Node node;
        node.id = nodeId;
        node.subgraph_id = parseNodeSubgraphId(node_json);
        node.position = parseNodePosition(node_json);
        parseNodeMachineConstraintAndMute(node, node_json);
        node.is_unresolved = true;
        node.unresolved_json = node_json;
        node.selected_recipe_key = rawRecipeKey;
        node.machine_key = rawMachineKey;
        node.name = node_json.value("name", rawRecipeKey.empty() ? "Unresolved" : rawRecipeKey);

        if (node_json.contains("ports") && node_json["ports"].is_object()) {
            for (auto it = node_json["ports"].begin(); it != node_json["ports"].end(); ++it) {
                if (!it.value().is_number()) continue;
                std::string slotKey = it.key();
                std::string origIdStr;
                uint64_t pid = allocateStoredOrNewPortId(it.value().get<uint64_t>(), origIdStr);
                Port p(pid, nodeId, "", slotKey, 0.0, false, true);
                if (!origIdStr.empty()) {
                    applyStoredPortConstraints(p, origIdStr, portConstraints, portConstraintModes);
                }
                if (slotKey.rfind("in:", 0) == 0 || slotKey.rfind("xin:", 0) == 0) {
                    node.input_ports.push_back(p.id);
                } else {
                    node.output_ports.push_back(p.id);
                }
                m_ports.push_back(p);
                addPortToIndex(p.id, m_ports.size() - 1);
            }
        }

        m_nodes.push_back(std::move(node));
        addNodeToIndex(nodeId, m_nodes.size() - 1);
        return;
    }

    const gamedata::Recipe* recipe = game_data.findRecipe(recipeKey);
    if (!recipe) return;

    Node node;
    node.id = nodeId;
    node.subgraph_id = parseNodeSubgraphId(node_json);
    node.position = parseNodePosition(node_json);
    parseNodeMachineConstraintAndMute(node, node_json);
    node.selected_recipe_key = recipeKey;
    node.name = node_json.value("name", recipe->name);

    if (!recipe->compatible_machine_ids.empty()) {
        bool machValid = !machKey.empty() &&
                         std::find(recipe->compatible_machine_ids.begin(),
                                   recipe->compatible_machine_ids.end(),
                                   machKey) != recipe->compatible_machine_ids.end();
        node.machine_key = machValid ? machKey : resolvePreferredMachine(recipe->compatible_machine_ids);
    } else {
        LOG(WARNING) << "Recipe '" << recipeKey << "' has no associated machines.";
        node.machine_key = "";
    }

    const gamedata::Machine* machine = game_data.findMachine(node.machine_key);
    const gamedata::Profile* profile =
        machine ? game_data.findProfile(machine->profile) : game_data.findProfile("default");

    node.params = gamedata::resolveInitialNodeParams(game_data, node.machine_key, node.selected_recipe_key, &m_resolvedGlobals);
    for (const auto& [pid, pv] : node.params) {
        const gamedata::ParameterDef* pdef = game_data.findParameter(pid);
        if (pdef &&
            (pdef->type == gamedata::ParameterType::Number || pdef->type == gamedata::ParameterType::Int) &&
            pv.isNumber() && std::isfinite(pv.asNumber())) {
            node.param_exprs[pid] = expr::formatNumberAsFormula(
                pv.asNumber(), pdef->type == gamedata::ParameterType::Int);
        }
    }

    if (node_json.contains("params") && node_json["params"].is_object()) {
        for (auto it = node_json["params"].begin(); it != node_json["params"].end(); ++it) {
            const std::string& paramId = it.key();
            const nlohmann::json& val = it.value();
            const gamedata::ParameterDef* pdef = game_data.findParameter(paramId);
            bool inProfile = profile &&
                             std::find(profile->params.begin(), profile->params.end(), paramId) != profile->params.end() &&
                             pdef != nullptr;
            if (!inProfile) {
                node.unresolved_params[paramId] = val;
                if (!m_warnedUnresolvedParam) {
                    m_warnedUnresolvedParam = true;
                    std::string msg = "Project contains unknown parameter IDs not in the loaded schema; preserved in memory.";
                    LOG(WARNING) << msg;
                    m_loadWarnings.push_back(std::move(msg));
                }
            } else if (pdef->type == gamedata::ParameterType::Number ||
                       pdef->type == gamedata::ParameterType::Int) {
                if (val.is_string()) {
                    const std::string rawExpr = expr::trimMathExpr(val.get<std::string>());
                    if (!rawExpr.empty()) {
                        node.param_exprs[paramId] = rawExpr;
                        const expr::UserMathEvalResult res = expr::evalUserMathExpr(rawExpr);
                        if (res.ok) {
                            node.params[paramId] = gamedata::ParamValue::number(res.value);
                        } else {
                            node.param_expr_errors[paramId] = res.error;
                            node.params.erase(paramId);
                            std::string msg = "INVALID FORMULA on node " + std::to_string(nodeId) +
                                              " parameter '" + paramId + "' ('" + rawExpr + "'): " + res.error;
                            LOG(WARNING) << msg;
                            m_loadWarnings.push_back(std::move(msg));
                        }
                    }
                } else if (val.is_number()) {
                    const double d = val.get<double>();
                    if (std::isfinite(d)) {
                        node.param_exprs[paramId] = expr::formatNumberAsFormula(
                            d, pdef->type == gamedata::ParameterType::Int);
                        node.params[paramId] = gamedata::ParamValue::number(d);
                    } else {
                        node.invalid_param_raw[paramId] = val;
                        LOG(WARNING) << "Node " << nodeId << " parameter '" << paramId
                                     << "' failed validation; using schema default.";
                    }
                } else {
                    node.invalid_param_raw[paramId] = val;
                    LOG(WARNING) << "Node " << nodeId << " parameter '" << paramId
                                 << "' failed validation; using schema default.";
                }
            } else {
                auto parsed = gamedata::ParamValue::fromJson(val);
                if (parsed.has_value()) {
                    node.params[paramId] = std::move(*parsed);
                } else {
                    node.invalid_param_raw[paramId] = val;
                    LOG(WARNING) << "Node " << nodeId << " parameter '" << paramId
                                 << "' failed validation; using schema default.";
                }
            }
        }
    } else {
        // Legacy v3 fallback for clock_speed and production_multiplier if present in JSON
        if (node_json.contains("clock_speed") && node_json["clock_speed"].is_number() && profile) {
            if (std::find(profile->params.begin(), profile->params.end(), "clock") != profile->params.end()) {
                const double cs = node_json["clock_speed"].get<double>();
                node.params["clock"] = gamedata::ParamValue::number(cs);
                node.param_exprs["clock"] = expr::formatNumberAsFormula(cs);
            }
        }
        if (node_json.contains("production_multiplier") && node_json["production_multiplier"].is_number() && profile) {
            double pm = node_json["production_multiplier"].get<double>();
            if (std::find(profile->params.begin(), profile->params.end(), "output_mult") != profile->params.end()) {
                node.params["output_mult"] = gamedata::ParamValue::number(pm);
                node.param_exprs["output_mult"] = expr::formatNumberAsFormula(pm);
            } else if (std::find(profile->params.begin(), profile->params.end(), "production_multiplier") != profile->params.end()) {
                node.params["production_multiplier"] = gamedata::ParamValue::number(pm);
                node.param_exprs["production_multiplier"] = expr::formatNumberAsFormula(pm);
            }
        }
    }

    // Build expected port slots
    struct ExpectedSlot {
        std::string slot_key;
        std::string resource_key;
        bool is_input;
    };
    std::vector<ExpectedSlot> expectedSlots;
    for (size_t i = 0; i < recipe->in.size(); ++i) {
        std::string sk = recipe->in[i].slot_key.empty() ? ("in:" + std::to_string(i)) : recipe->in[i].slot_key;
        expectedSlots.push_back({sk, recipe->in[i].res.value_or(""), true});
    }
    if (profile) {
        for (const auto& ep : profile->extra_ports) {
            if (ep.dir == "in") {
                std::string sk = ep.slot_key.empty() ? ("xin:" + ep.id) : ep.slot_key;
                expectedSlots.push_back({sk, ep.resource.value_or(""), true});
            }
        }
    }
    for (size_t i = 0; i < recipe->out.size(); ++i) {
        std::string sk = recipe->out[i].slot_key.empty() ? ("out:" + std::to_string(i)) : recipe->out[i].slot_key;
        expectedSlots.push_back({sk, recipe->out[i].res.value_or(""), false});
    }
    if (profile) {
        for (const auto& ep : profile->extra_ports) {
            if (ep.dir == "out") {
                std::string sk = ep.slot_key.empty() ? ("xout:" + ep.id) : ep.slot_key;
                expectedSlots.push_back({sk, ep.resource.value_or(""), false});
            }
        }
    }

    std::unordered_map<std::string, uint64_t> storedSlotToId;
    if (node_json.contains("ports") && node_json["ports"].is_object()) {
        for (auto it = node_json["ports"].begin(); it != node_json["ports"].end(); ++it) {
            if (it.value().is_number()) {
                storedSlotToId[it.key()] = it.value().get<uint64_t>();
            }
        }
    } else {
        const auto& savedIn = node_json.value("input_ports", nlohmann::json::array());
        if (savedIn.is_array()) {
            for (size_t i = 0; i < savedIn.size(); ++i) {
                if (savedIn[i].is_number()) {
                    storedSlotToId["in:" + std::to_string(i)] = savedIn[i].get<uint64_t>();
                }
            }
        }
        const auto& savedOut = node_json.value("output_ports", nlohmann::json::array());
        if (savedOut.is_array()) {
            for (size_t i = 0; i < savedOut.size(); ++i) {
                if (savedOut[i].is_number()) {
                    storedSlotToId["out:" + std::to_string(i)] = savedOut[i].get<uint64_t>();
                }
            }
        }
    }

    std::unordered_set<std::string> matchedSlots;
    for (const auto& es : expectedSlots) {
        matchedSlots.insert(es.slot_key);
        std::optional<uint64_t> storedId;
        auto it = storedSlotToId.find(es.slot_key);
        if (it != storedSlotToId.end()) {
            storedId = it->second;
        }
        std::string origIdStr;
        uint64_t pid = allocateStoredOrNewPortId(storedId, origIdStr);
        Port p(pid, nodeId, es.resource_key, es.slot_key, 0.0, true, false);
        if (!origIdStr.empty()) {
            applyStoredPortConstraints(p, origIdStr, portConstraints, portConstraintModes);
        }
        if (es.is_input) {
            node.input_ports.push_back(p.id);
        } else {
            node.output_ports.push_back(p.id);
        }
        m_ports.push_back(p);
        addPortToIndex(p.id, m_ports.size() - 1);
    }

    // §8.2: Stored slot key missing in the current data is created as an unresolved
    // input (in:/xin:) or output (out:/xout:) port (inactive, wires INACTIVE) and kept.
    for (const auto& [slotKey, rawPid] : storedSlotToId) {
        if (matchedSlots.find(slotKey) != matchedSlots.end()) continue;
        std::string origIdStr;
        uint64_t pid = allocateStoredOrNewPortId(rawPid, origIdStr);
        Port p(pid, nodeId, "", slotKey, 0.0, false, true);
        if (!origIdStr.empty()) {
            applyStoredPortConstraints(p, origIdStr, portConstraints, portConstraintModes);
        }
        if (slotKey.rfind("in:", 0) == 0 || slotKey.rfind("xin:", 0) == 0) {
            node.input_ports.push_back(p.id);
        } else {
            node.output_ports.push_back(p.id);
        }
        m_ports.push_back(p);
        addPortToIndex(p.id, m_ports.size() - 1);
    }

    m_nodes.push_back(std::move(node));
    addNodeToIndex(nodeId, m_nodes.size() - 1);
}

void FactoryGraph::deserializeConnection(const nlohmann::json& conn_json) {
    Connection conn;
    conn.id = conn_json.value("id", static_cast<uint64_t>(-1));
    conn.from_port = conn_json.value("from_port", static_cast<uint64_t>(-1));
    conn.to_port = conn_json.value("to_port", static_cast<uint64_t>(-1));

    if (conn.id == static_cast<uint64_t>(-1) ||
        conn.from_port == static_cast<uint64_t>(-1) ||
        conn.to_port == static_cast<uint64_t>(-1)) {
        LOG(ERROR) << "Invalid connection data in saved graph: missing IDs.";
        return;
    }

    Port* fromPort = getPort(conn.from_port);
    Port* toPort = getPort(conn.to_port);

    if (!fromPort || !toPort) {
        LOG(WARNING) << "Skipping connection " << conn.id
                     << ": Ports " << conn.from_port << "->" << conn.to_port
                     << " do not exist.";
        return;
    }

    if (isInputPort(fromPort->id) || !isInputPort(toPort->id)) {
        LOG(WARNING) << "Skipping connection " << conn.id
                     << ": Port direction mismatch.";
        return;
    }

    conn.resource_key = !fromPort->resource_key.empty()
                            ? fromPort->resource_key
                            : conn_json.value("resource_key", "");

    if (conn_json.contains("waypoints") && conn_json["waypoints"].is_array()) {
        for (const auto& wpJson : conn_json["waypoints"]) {
            if (wpJson.is_array() && wpJson.size() >= 2 &&
                wpJson[0].is_number() && wpJson[1].is_number()) {
                Vec2 wp{wpJson[0].get<float>(), wpJson[1].get<float>()};
                if (wp.isFinite()) {
                    conn.waypoints.push_back(wp);
                }
            } else {
                LOG(WARNING) << "Skipping malformed waypoint entry on connection " << conn.id;
            }
        }
    }
    if (conn_json.contains("label_waypoint")) {
        const auto& lw = conn_json["label_waypoint"];
        if (lw.is_number_integer()) {
            const int64_t rawIdx = lw.get<int64_t>();
            if (rawIdx >= 0 && static_cast<size_t>(rawIdx) < conn.waypoints.size()) {
                conn.label_waypoint_index = static_cast<size_t>(rawIdx);
            } else {
                LOG(WARNING) << "Ignoring out-of-range label_waypoint " << rawIdx
                             << " on connection " << conn.id;
            }
        } else {
            LOG(WARNING) << "Ignoring malformed label_waypoint on connection " << conn.id;
        }
    }

    if (conn.id >= m_nextConnectionId) m_nextConnectionId = conn.id + 1;

    m_connections.push_back(conn);
    addConnectionToIndex(conn.id, m_connections.size() - 1);
    m_connectionsByPort.insert({conn.from_port, conn.id});
    m_connectionsByPort.insert({conn.to_port, conn.id});
}
