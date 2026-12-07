#ifndef IDUTILS_H
#define IDUTILS_H

#include <cstdint>
#include "imgui_node_editor.h"

namespace IdUtils
{
    namespace ed = ax::NodeEditor;

    // Eight disjoint 0x10000000-sized handle spaces (268M handles per kind; Subgraphs spec §3.1).
    static constexpr uintptr_t ID_RANGE_SIZE           = 0x10000000u;
    static constexpr uintptr_t NODE_ID_OFFSET          = 0x10000000u;
    static constexpr uintptr_t PIN_ID_OFFSET           = 0x20000000u;
    static constexpr uintptr_t LINK_ID_OFFSET          = 0x30000000u;
    static constexpr uintptr_t SUBGRAPH_NODE_ID_OFFSET = 0x40000000u;
    static constexpr uintptr_t SUBGRAPH_PIN_ID_OFFSET  = 0x50000000u;
    static constexpr uintptr_t PORTAL_NODE_ID_OFFSET   = 0x60000000u;
    static constexpr uintptr_t PORTAL_PIN_ID_OFFSET    = 0x70000000u;
    static constexpr uintptr_t VISUAL_LINK_ID_OFFSET   = 0x80000000u;

    enum class NodeIdKind : uint8_t {
        RealNode,
        SubgraphCard,
        BoundaryPortal,
        Unknown
    };

    enum class PinIdKind : uint8_t {
        RealPin,
        ProxyPin,
        PortalPin,
        Unknown
    };

    enum class LinkIdKind : uint8_t {
        RealLink,
        VisualLink,
        Unknown
    };

    // ---- Converters: Real graph entities ----
    static inline ed::NodeId toNodeId(uint64_t id) { return ed::NodeId(reinterpret_cast<void*>(static_cast<uintptr_t>(id) + NODE_ID_OFFSET)); }
    static inline ed::PinId  toPinId(uint64_t id)  { return ed::PinId(reinterpret_cast<void*>(static_cast<uintptr_t>(id) + PIN_ID_OFFSET)); }
    static inline ed::LinkId toLinkId(uint64_t id) { return ed::LinkId(reinterpret_cast<void*>(static_cast<uintptr_t>(id) + LINK_ID_OFFSET)); }

    static inline uint64_t fromNodeId(ed::NodeId id) { return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(id.AsPointer()) - NODE_ID_OFFSET); }
    static inline uint64_t fromPinId(ed::PinId id)   { return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(id.AsPointer()) - PIN_ID_OFFSET); }
    static inline uint64_t fromLinkId(ed::LinkId id) { return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(id.AsPointer()) - LINK_ID_OFFSET); }

    // ---- Converters: Subgraph Cards, Proxy Pins, Boundary Portals & Visual Links ----
    static inline ed::NodeId toSubgraphNodeId(uint64_t subgraphId) { return ed::NodeId(reinterpret_cast<void*>(static_cast<uintptr_t>(subgraphId) + SUBGRAPH_NODE_ID_OFFSET)); }
    static inline ed::PinId  toProxyPinId(uint64_t internedId)     { return ed::PinId(reinterpret_cast<void*>(static_cast<uintptr_t>(internedId) + SUBGRAPH_PIN_ID_OFFSET)); }
    static inline ed::NodeId toPortalNodeId(uint64_t peerPortId)   { return ed::NodeId(reinterpret_cast<void*>(static_cast<uintptr_t>(peerPortId) + PORTAL_NODE_ID_OFFSET)); }
    static inline ed::PinId  toPortalPinId(uint64_t peerPortId)    { return ed::PinId(reinterpret_cast<void*>(static_cast<uintptr_t>(peerPortId) + PORTAL_PIN_ID_OFFSET)); }
    static inline ed::LinkId toVisualLinkId(uint64_t internedId)   { return ed::LinkId(reinterpret_cast<void*>(static_cast<uintptr_t>(internedId) + VISUAL_LINK_ID_OFFSET)); }

    static inline uint64_t fromSubgraphNodeId(ed::NodeId id) { return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(id.AsPointer()) - SUBGRAPH_NODE_ID_OFFSET); }
    static inline uint64_t fromProxyPinId(ed::PinId id)      { return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(id.AsPointer()) - SUBGRAPH_PIN_ID_OFFSET); }
    static inline uint64_t fromPortalNodeId(ed::NodeId id)   { return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(id.AsPointer()) - PORTAL_NODE_ID_OFFSET); }
    static inline uint64_t fromPortalPinId(ed::PinId id)     { return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(id.AsPointer()) - PORTAL_PIN_ID_OFFSET); }
    static inline uint64_t fromVisualLinkId(ed::LinkId id)   { return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(id.AsPointer()) - VISUAL_LINK_ID_OFFSET); }

    // ---- Handle Classifiers ----
    static inline NodeIdKind classifyNodeId(ed::NodeId id) {
        const uintptr_t raw = reinterpret_cast<uintptr_t>(id.AsPointer());
        if (raw >= NODE_ID_OFFSET && raw < NODE_ID_OFFSET + ID_RANGE_SIZE) {
            return NodeIdKind::RealNode;
        }
        if (raw >= SUBGRAPH_NODE_ID_OFFSET && raw < SUBGRAPH_NODE_ID_OFFSET + ID_RANGE_SIZE) {
            return NodeIdKind::SubgraphCard;
        }
        if (raw >= PORTAL_NODE_ID_OFFSET && raw < PORTAL_NODE_ID_OFFSET + ID_RANGE_SIZE) {
            return NodeIdKind::BoundaryPortal;
        }
        return NodeIdKind::Unknown;
    }

    static inline PinIdKind classifyPinId(ed::PinId id) {
        const uintptr_t raw = reinterpret_cast<uintptr_t>(id.AsPointer());
        if (raw >= PIN_ID_OFFSET && raw < PIN_ID_OFFSET + ID_RANGE_SIZE) {
            return PinIdKind::RealPin;
        }
        if (raw >= SUBGRAPH_PIN_ID_OFFSET && raw < SUBGRAPH_PIN_ID_OFFSET + ID_RANGE_SIZE) {
            return PinIdKind::ProxyPin;
        }
        if (raw >= PORTAL_PIN_ID_OFFSET && raw < PORTAL_PIN_ID_OFFSET + ID_RANGE_SIZE) {
            return PinIdKind::PortalPin;
        }
        return PinIdKind::Unknown;
    }

    static inline LinkIdKind classifyLinkId(ed::LinkId id) {
        const uintptr_t raw = reinterpret_cast<uintptr_t>(id.AsPointer());
        if (raw >= LINK_ID_OFFSET && raw < LINK_ID_OFFSET + ID_RANGE_SIZE) {
            return LinkIdKind::RealLink;
        }
        if (raw >= VISUAL_LINK_ID_OFFSET && raw < VISUAL_LINK_ID_OFFSET + ID_RANGE_SIZE) {
            return LinkIdKind::VisualLink;
        }
        return LinkIdKind::Unknown;
    }
}
#endif //IDUTILS_H
