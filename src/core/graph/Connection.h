#ifndef CONNECTION_H
#define CONNECTION_H
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "core/graph/GraphMath.h"

enum class WireState {
    OK,
    INACTIVE,
    INVALID
};

struct Connection {
    using WireState = ::WireState;

    double rate = 0.0;
    uint64_t id = 0;
    uint64_t from_port = 0; // Port number on the originating node
    uint64_t to_port = 0; // Port number on the destination node
    std::string resource_key;
    WireState state = WireState::OK;
    std::vector<Vec2> waypoints; // Canvas-space intermediate points ordered from_port -> to_port
    std::optional<size_t> label_waypoint_index; // If set (< waypoints.size()), flow label is anchored on waypoints[*label_waypoint_index]

    Connection() = default;

    Connection(uint64_t id, uint64_t from_port, uint64_t to_port, std::string resource_key,
               WireState state = WireState::OK)
        : id(id),
          from_port(from_port),
          to_port(to_port),
          resource_key(std::move(resource_key)),
          state(state) {
    }

    friend bool operator==(const Connection &lhs, const Connection &rhs) {
        return lhs.id == rhs.id;
    }

    friend bool operator!=(const Connection &lhs, const Connection &rhs) {
        return !(lhs == rhs);
    }

};
namespace std {
    template <>
    struct hash<Connection> {
        std::size_t operator()(const Connection& c) const noexcept {
            return std::hash<uint64_t>{}(c.id);
        }
    };
}
#endif //CONNECTION_H
