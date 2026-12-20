#ifndef NODE_H
#define NODE_H
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>
#include <nlohmann/json.hpp>
#include "core/data/GameDataV4.h"
#include "core/graph/GraphMath.h"
#include "core/graph/Port.h"
#include "core/graph/Subgraph.h"

enum class NodeKind {
    Recipe,
    ResourceSource, // Virtual import terminal (0 inputs, 1 output out:0)
    ResourceSink    // Virtual export terminal (1 input in:0, 0 outputs)
};

inline const char* nodeKindToString(NodeKind kind) {
    switch (kind) {
        case NodeKind::ResourceSource: return "resource_source";
        case NodeKind::ResourceSink:   return "resource_sink";
        case NodeKind::Recipe:
        default:                       return "recipe";
    }
}

inline NodeKind nodeKindFromString(std::string_view s) {
    if (s == "resource_source") return NodeKind::ResourceSource;
    if (s == "resource_sink")   return NodeKind::ResourceSink;
    return NodeKind::Recipe;
}

struct ReplaceRecipeResult {
    bool ok = false;
    size_t preserved_ports = 0;
    size_t preserved_connections = 0;
    size_t dropped_connections = 0;
};

struct Node {
    std::string name;

    uint64_t id = 0;
    uint64_t subgraph_id = kRootSubgraphId; // 0 = Root canvas
    NodeKind kind = NodeKind::Recipe;
    std::string virtual_resource_key; // Populated for ResourceSource / ResourceSink
    std::string machine_key;
    std::string selected_recipe_key;

    bool isVirtualTerminal() const {
        return kind != NodeKind::Recipe;
    }

    Vec2 position{0.0f, 0.0f};
    Vec2 size{0.0f, 0.0f};

    std::unordered_map<std::string, gamedata::ParamValue> params;
    std::unordered_map<std::string, std::string> param_exprs;       // Source of truth for Number/Int params
    std::unordered_map<std::string, std::string> param_expr_errors; // Runtime diagnostics for invalid param formulas
    nlohmann::json unresolved_params = nlohmann::json::object();
    nlohmann::json invalid_param_raw = nlohmann::json::object();

    std::string machine_constraint_expr;                              // Source of truth (empty = unconstrained)
    double machine_constraint = -1.0;                                 // Derived runtime cache (< 0 = unconstrained)
    std::string machine_constraint_error;                             // Runtime diagnostic (not serialized)
    ConstraintMode machine_constraint_mode = ConstraintMode::AUTO;
    bool muted = false;
    bool local_only = false; // Virtual terminals: when false, exposed as replaceable stub pin on parent Subgraph Cards

    bool is_unresolved = false;
    nlohmann::json unresolved_json = nlohmann::json::object();

    mutable double machine_count = 0.0;
    mutable double crafts = 0.0;

    std::vector<uint64_t> input_ports;
    std::vector<uint64_t> output_ports;

    Node() = default;

    Node(std::string name, uint64_t id)
        : name(std::move(name)), id(id) {
    }

    friend bool operator==(const Node &lhs, const Node &rhs) {
        return lhs.id == rhs.id;
    }

    friend bool operator!=(const Node &lhs, const Node &rhs) {
        return !(lhs == rhs);
    }
};

namespace std {
    template <>
    struct hash<Node> {
        std::size_t operator()(const Node& n) const noexcept {
            return std::hash<uint64_t>{}(n.id);
        }
    };
}

#endif //NODE_H
