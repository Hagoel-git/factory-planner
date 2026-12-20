#ifndef SUBGRAPH_H
#define SUBGRAPH_H

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "core/graph/GraphMath.h"

inline constexpr uint64_t kRootSubgraphId = 0;

struct SubgraphCamera {
    Vec2 scroll{0.0f, 0.0f};
    float zoom = 1.0f;
    bool initialized = false; // false -> first entry runs fitView()

    bool operator==(const SubgraphCamera&) const = default;
};

enum class SubgraphIconKind {
    Auto,     // Auto-infer: primary output resource -> dominant machine -> default glyph
    Resource, // Explicit Resource ID override
    Machine   // Explicit Machine ID override
};

inline const char* subgraphIconKindToString(SubgraphIconKind kind) {
    switch (kind) {
        case SubgraphIconKind::Resource: return "resource";
        case SubgraphIconKind::Machine:  return "machine";
        case SubgraphIconKind::Auto:
        default:                         return "auto";
    }
}

inline SubgraphIconKind subgraphIconKindFromString(std::string_view s) {
    if (s == "resource") return SubgraphIconKind::Resource;
    if (s == "machine")  return SubgraphIconKind::Machine;
    return SubgraphIconKind::Auto;
}

struct SubgraphIconSpec {
    SubgraphIconKind kind = SubgraphIconKind::Auto;
    std::string id; // Empty when kind == Auto

    bool operator==(const SubgraphIconSpec&) const = default;
};

struct Subgraph {
    uint64_t id = 0;                      // Always >= 1 (0 is reserved for Root)
    std::string name;
    uint64_t parent_id = kRootSubgraphId; // 0 = Root canvas

    Vec2 position{0.0f, 0.0f};            // Card position in parent canvas coordinates
    Vec2 size{0.0f, 0.0f};                // Derived layout cache (never serialized)

    bool muted = false;                   // Inherited mute flag (S9)
    bool hide_unwired_pins = false;       // Hide unwired internal recipe ports on card (S2)

    std::string accent_color;             // Preset key or "#RRGGBB"; empty = theme default (S7)
    SubgraphIconSpec icon;                // Auto or explicit Resource/Machine icon (S7)

    SubgraphCamera camera;                // Saved viewport scroll/zoom when inside this subgraph

    // Saved canvas positions of Boundary Portal Cards inside this subgraph,
    // keyed by external peer Port ID (S4).
    std::unordered_map<uint64_t, Vec2> portal_positions;
};

// Canonical endpoint key for per-canvas crossing/bundled link waypoints (S6).
enum class VisualEndpointKind : uint8_t {
    RealPort,          // Direct node's Port on this canvas (id = port_id)
    SubgraphProxyPin,  // Direct child Subgraph Card's proxy pin (id = child_subgraph_id, resource_key, is_output)
    BoundaryPortal     // Boundary Portal Card on this canvas (id = external_peer_port_id, is_output = !peerIsInput)
};

inline const char* visualEndpointKindToString(VisualEndpointKind kind) {
    switch (kind) {
        case VisualEndpointKind::RealPort:         return "port";
        case VisualEndpointKind::SubgraphProxyPin: return "proxy";
        case VisualEndpointKind::BoundaryPortal:   return "portal";
        default:                                   return "port";
    }
}

inline std::optional<VisualEndpointKind> visualEndpointKindFromString(std::string_view s) {
    if (s == "port")   return VisualEndpointKind::RealPort;
    if (s == "proxy")  return VisualEndpointKind::SubgraphProxyPin;
    if (s == "portal") return VisualEndpointKind::BoundaryPortal;
    return std::nullopt;
}

struct VisualEndpointKey {
    VisualEndpointKind kind = VisualEndpointKind::RealPort;
    uint64_t id = 0;           // port_id, child_subgraph_id, or external_peer_port_id
    std::string resource_key;  // Populated for SubgraphProxyPin; empty otherwise
    bool is_output = false;    // Visual pin direction on this canvas

    bool operator==(const VisualEndpointKey&) const = default;
};

struct CrossingWaypointKey {
    uint64_t canvas_subgraph_id = kRootSubgraphId;
    VisualEndpointKey from; // Always visual output endpoint
    VisualEndpointKey to;   // Always visual input endpoint

    bool operator==(const CrossingWaypointKey&) const = default;
};

struct CrossingWaypointData {
    std::vector<Vec2> waypoints;
    std::optional<size_t> label_waypoint_index;

    bool operator==(const CrossingWaypointData&) const = default;
};

namespace std {

template <>
struct hash<VisualEndpointKey> {
    std::size_t operator()(const VisualEndpointKey& k) const noexcept {
        auto combine = [](std::size_t& seed, std::size_t h) noexcept {
            seed ^= h + 0x9e3779b97f4a7c15ULL + (seed << 6) + (seed >> 2);
        };
        std::size_t seed = std::hash<uint8_t>{}(static_cast<uint8_t>(k.kind));
        combine(seed, std::hash<uint64_t>{}(k.id));
        combine(seed, std::hash<std::string>{}(k.resource_key));
        combine(seed, std::hash<bool>{}(k.is_output));
        return seed;
    }
};

template <>
struct hash<CrossingWaypointKey> {
    std::size_t operator()(const CrossingWaypointKey& k) const noexcept {
        auto combine = [](std::size_t& seed, std::size_t h) noexcept {
            seed ^= h + 0x9e3779b97f4a7c15ULL + (seed << 6) + (seed >> 2);
        };
        std::size_t seed = std::hash<uint64_t>{}(k.canvas_subgraph_id);
        combine(seed, std::hash<VisualEndpointKey>{}(k.from));
        combine(seed, std::hash<VisualEndpointKey>{}(k.to));
        return seed;
    }
};

} // namespace std

#endif // SUBGRAPH_H
