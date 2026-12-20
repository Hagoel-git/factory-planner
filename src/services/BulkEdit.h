#ifndef BULKEDIT_H
#define BULKEDIT_H

#include "core/data/GameDataV4.h"
#include "services/UndoRedoSystem.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

class FactoryGraph;

struct SharedParamInfo {
    const gamedata::ParameterDef* def = nullptr;
    bool is_uniform = false;
    gamedata::ParamValue uniform_value;
    bool all_have_formula = false;
    bool has_uniform_formula = false;
    std::string uniform_formula;

    // Intersection of effective bounds across all selected nodes
    bool has_min = false;
    bool has_max = false;
    double min_val = 0.0;
    double max_val = 0.0;

    // Intersection of allowed choices across all selected nodes
    std::vector<std::string> allowed_options;
    std::vector<std::string> allowed_resources;

    // For Slots parameters when every selected node has the same slot_count > 0
    int common_slot_count = -1;
    std::vector<bool> slot_is_uniform;
    std::vector<std::optional<std::string>> slot_uniform_values;
};

struct SharedInspectorData {
    std::vector<uint64_t> valid_node_ids;
    bool any_unmuted = false;
    bool all_muted = false;

    std::vector<std::string> common_machines;
    bool machine_is_uniform = false;
    std::string uniform_machine_key;

    std::vector<SharedParamInfo> shared_params;
};

// Pure headless computation of common machines and shared visible profile parameters
// across a multi-node selection (`REV-2`).
SharedInspectorData computeSharedInspectorData(
    const FactoryGraph& graph,
    const std::vector<uint64_t>& nodeIds);

// Builds a single undoable CompositeCommand changing all selected compatible nodes to newMachineKey.
// Returns nullptr if no node would actually change.
std::unique_ptr<CompositeCommand> buildBulkChangeMachineCommand(
    const FactoryGraph& graph,
    const std::vector<uint64_t>& nodeIds,
    const std::string& newMachineKey);

// Builds a single undoable CompositeCommand setting a non-formula parameter (Bool, Enum, ResourceChoice, Slots)
// across all selected nodes whose profile includes paramId.
std::unique_ptr<CompositeCommand> buildBulkChangeParamCommand(
    const FactoryGraph& graph,
    const std::vector<uint64_t>& nodeIds,
    const std::string& paramId,
    const gamedata::ParamValue& newValue);

// Builds a single undoable CompositeCommand setting a Number/Int parameter formula across all
// selected nodes whose profile includes paramId, preserving each node's individual previous formula.
std::unique_ptr<CompositeCommand> buildBulkChangeParamFormulaCommand(
    const FactoryGraph& graph,
    const std::vector<uint64_t>& nodeIds,
    const std::string& paramId,
    const std::optional<std::string>& newFormula);

// Builds a single undoable CompositeCommand updating a single slot index across all selected nodes
// sharing a Slots parameter.
std::unique_ptr<CompositeCommand> buildBulkChangeSlotCommand(
    const FactoryGraph& graph,
    const std::vector<uint64_t>& nodeIds,
    const std::string& paramId,
    size_t slotIndex,
    const std::optional<std::string>& optionKey);

#endif // BULKEDIT_H
