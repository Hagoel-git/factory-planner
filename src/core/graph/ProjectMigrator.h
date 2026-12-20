#ifndef PROJECTMIGRATOR_H
#define PROJECTMIGRATOR_H

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "core/data/GameData.h"
#include "core/graph/Connection.h"
#include "core/graph/FactoryGraph.h"
#include "core/graph/GraphDiagnostics.h"
#include "core/graph/Node.h"
#include "core/graph/Subgraph.h"

struct MigrationOptions {
    bool allow_different_game_id = false; // M1: permit migrating when target.game.id != source.game.id
    bool remap_reordered_ports = true;    // M2: rescue ports when recipe I/O slot order changed
};

struct MigrationNodeRef {
    uint64_t node_id = 0;
    uint64_t subgraph_id = kRootSubgraphId;
    std::string node_name;
    std::string subgraph_path; // e.g. "Root" or "Root / Petrochem"
};

struct UnresolvedNodeInfo {
    MigrationNodeRef node;
    NodeKind kind = NodeKind::Recipe;
    std::string recipe_key;
    std::string machine_key;
    std::string resource_key; // For virtual terminals
    bool was_already_unresolved = false;
};

struct RemappedPortInfo {
    MigrationNodeRef node;
    uint64_t port_id = 0;
    std::string old_slot_key;
    std::string new_slot_key;
    std::string resource_key;
};

struct MachineFallbackInfo {
    MigrationNodeRef node;
    std::string old_machine_key;
    std::string new_machine_key;
};

struct WireImpactInfo {
    uint64_t connection_id = 0;
    uint64_t from_node_id = 0;
    uint64_t to_node_id = 0;
    std::string from_node_name;
    std::string to_node_name;
    WireState state = WireState::OK; // INVALID or INACTIVE
    std::string from_resource;
    std::string to_resource;
};

struct MigrationReport {
    std::string source_game_id;
    std::string source_game_name;
    std::string source_data_version;
    std::string target_game_id;
    std::string target_game_name;
    std::string target_data_version;
    bool game_id_changed = false;

    size_t total_nodes = 0;
    size_t resolved_unchanged = 0;
    size_t resolved_via_alias = 0;       // Recipe, machine, or virtual resource resolved through id_aliases
    size_t newly_resolved_nodes = 0;     // Previously unresolved, now resolved in target pack
    size_t newly_unresolved_nodes = 0;   // Previously resolved, now unresolved
    size_t still_unresolved_nodes = 0;   // Unresolved in both source and target
    size_t removed_port_slots = 0;       // Stored slots that became inactive unresolved ports
    size_t added_port_slots = 0;         // New slots present in target recipe/profile
    size_t unknown_params_preserved = 0;
    size_t unknown_globals_preserved = 0;
    size_t preferred_machines_aliased = 0;
    size_t preferred_machines_dropped = 0;

    std::vector<UnresolvedNodeInfo> unresolved_nodes;
    std::vector<RemappedPortInfo> remapped_ports;
    std::vector<MachineFallbackInfo> machine_fallbacks;
    std::vector<WireImpactInfo> broken_wires;
    std::vector<std::string> warnings;
    std::vector<GraphProblem> problems;

    bool hasErrors() const;
    bool hasWarnings() const;
};

struct MigrationResult {
    bool ok = false;
    std::string error;
    std::unique_ptr<FactoryGraph> migrated_graph;
    MigrationReport report;
};

class ProjectMigrator {
public:
    // Performs a headless dry-run migration of `source` against `targetGameData`.
    // Never mutates `source`. Returns a ready-to-apply migrated FactoryGraph alongside a detailed report.
    static MigrationResult migrate(const FactoryGraph& source,
                                   std::shared_ptr<const GameData> targetGameData,
                                   const MigrationOptions& options = {});

    // Sanitizes a version or pack token for safe embedding in filenames (e.g. backups, copy suggestions).
    static std::string sanitizeFilenameToken(std::string_view raw);

    // Computes a non-clobbering backup path next to `projectPath`, e.g.
    // `<stem>.<old_ver>.fpp.bak` (or `<stem>.<old_ver>.fpp.bak.1`, `.2`, ... if already present).
    static std::filesystem::path buildBackupPath(const std::filesystem::path& projectPath,
                                                 std::string_view sourceDataVersion);

    // Suggests a default filename for "Migrate & Save Copy...", e.g. `<stem>_<target_ver>.fpp`.
    static std::filesystem::path buildCopyDefaultPath(const std::filesystem::path& projectPath,
                                                      std::string_view targetDataVersion);
};

#endif // PROJECTMIGRATOR_H
