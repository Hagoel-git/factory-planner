#ifndef RECIPESEARCHINDEX_H
#define RECIPESEARCHINDEX_H

#include "core/data/GameDataV4.h"
#include "core/data/NodeEvaluator.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace gamedata {

enum class RecipeSearchContextKind {
    All,
    ProducingResource, // Dragging from an input port -> recipes outputting resource
    ConsumingResource  // Dragging from an output port -> recipes inputting resource
};

enum class RecipeSearchField {
    Any,
    Name,
    Input,
    Output,
    Machine,
    Category,
    Setup
};

enum class RecipeSearchScope {
    Any,
    Input,
    Output,
    Machine
};

struct RecipeSearchToken {
    RecipeSearchField field = RecipeSearchField::Any;
    std::string text; // ASCII-lowercased, non-empty
    bool explicit_prefix = false;

    bool operator==(const RecipeSearchToken&) const = default;
};

struct ParsedRecipeQuery {
    std::vector<RecipeSearchToken> tokens;
    std::string normalized;

    bool empty() const { return tokens.empty(); }
    bool operator==(const ParsedRecipeQuery&) const = default;
};

enum class RecipePickerTristate {
    Any,
    Yes,
    No
};

struct RecipePickerRangeValue {
    std::optional<double> min_val;
    std::optional<double> max_val;

    bool active() const { return min_val.has_value() || max_val.has_value(); }
    bool operator==(const RecipePickerRangeValue& other) const {
        auto optEq = [](const std::optional<double>& a, const std::optional<double>& b) {
            if (a.has_value() != b.has_value()) return false;
            return !a.has_value() || (*a == *b);
        };
        return optEq(min_val, other.min_val) && optEq(max_val, other.max_val);
    }
};

enum class RecipePickerSortKind {
    Relevance,
    Quantity,
    Name,
    CraftTime,
    Inputs,
    Custom
};

// Pure headless helper: parses multi-token whitespace-separated query with optional
// explicit field prefixes (`in:`, `out:`, `m:`, `machine:`, `cat:`, `category:`, `setup:`, `name:`)
// and optional double-quoted phrases (`in:"iron ore"`). Unprefixed tokens inherit `quickScope`.
ParsedRecipeQuery parseRecipeQuery(
    std::string_view rawQuery,
    RecipeSearchScope quickScope = RecipeSearchScope::Any);

// Pure headless helper: strictly Per-Craft port quantity string (never scaled by project rate unit).
std::string formatRecipePortAmount(const GamePackage& pkg, const RecipePort& port);

// Pure headless helper: Per-Craft recipe craft time string (e.g. "2.5s" or "2.5s (50t)").
std::string formatRecipeCraftTime(const GamePackage& pkg, const Recipe& recipe);

// Pure headless helper: computes expected per-craft quantity (sum of amount * chance)
// of `resourceId` on the matching port side (outputs for ProducingResource, inputs for
// ConsumingResource). Returns 0.0 when contextKind == All or no matching ports exist.
double computeContextResourceQuantity(
    const Recipe& recipe,
    RecipeSearchContextKind contextKind,
    std::string_view resourceId);

// Pure headless helper: computes next highlighted row index for Up/Down/PageUp/PageDown navigation.
int stepRecipePickerHighlight(int currentRow, int rowCount, int delta);

// Precomputed, cache-friendly multi-field search index for a GamePackage's recipes (REV-4).
// Headless: lives in core_gamedata with no ImGui/GL dependency. Never evaluates row_meta or
// picker filter/sort/tab expressions at build time.
class RecipeSearchIndex {
public:
    static RecipeSearchIndex build(
        const GamePackage& pkg,
        const std::atomic<bool>* cancelFlag = nullptr,
        const std::function<void(float)>& progressCb = nullptr);
    static std::string toAsciiLower(std::string_view text);

    size_t recipeCount() const { return m_spans.size(); }
    bool empty() const { return m_spans.empty(); }

    // Contiguous lowered field slices for recipe `recipeIdx` (items separated by '\0').
    std::string_view haystack(uint32_t recipeIdx) const;
    std::string_view nameOnlyField(uint32_t recipeIdx) const;
    std::string_view nameField(uint32_t recipeIdx) const;
    std::string_view inputField(uint32_t recipeIdx) const;
    std::string_view outputField(uint32_t recipeIdx) const;
    std::string_view machineField(uint32_t recipeIdx) const;
    std::string_view categoryField(uint32_t recipeIdx) const;
    std::string_view setupField(uint32_t recipeIdx) const;

    bool matchesLower(uint32_t recipeIdx, std::string_view lowerQuery) const;
    bool matchesToken(uint32_t recipeIdx, const RecipeSearchToken& token) const;
    bool matchesQuery(uint32_t recipeIdx, const ParsedRecipeQuery& query) const;

    // Inverted posting lists (deduplicated, sorted by recipe index ascending).
    const std::vector<uint32_t>& producing(std::string_view resourceId) const;
    const std::vector<uint32_t>& consuming(std::string_view resourceId) const;

    size_t machineCount() const { return m_byMachine.size(); }
    const std::vector<uint32_t>& byMachine(size_t machineIdx) const;
    const std::vector<uint32_t>& byMachine(std::string_view machineId) const;
    std::span<const uint32_t> recipeMachines(uint32_t recipeIdx) const;
    bool recipeHasMachine(uint32_t recipeIdx, uint32_t machineIdx) const;

    size_t categoryCount() const { return m_categories.size(); }
    const std::vector<std::string>& categories() const { return m_categories; }
    const std::string& categoryIconMachineId(size_t categoryIdx) const;
    const std::vector<uint32_t>& byCategory(size_t categoryIdx) const;
    const std::vector<uint32_t>& byCategory(std::string_view categoryId) const;
    int32_t recipeCategoryIndex(uint32_t recipeIdx) const;

    // Static metadata about profile `extra_ports` so packs without extra ports (or queries
    // unrelated to any static extra-port resource) incur zero evaluation overhead.
    struct StaticExtraPortResourceMeta {
        std::string resource_id;
        std::string lower_name;
        std::string lower_id;
        std::vector<uint32_t> machine_indices;
    };

    bool hasAnyExtraPorts() const { return m_hasAnyExtraPorts; }
    bool couldExtraPortsMatchResource(std::string_view resourceId) const;
    bool couldExtraPortsMatchToken(const RecipeSearchToken& token) const;
    const std::vector<uint32_t>& recipesWithExtraPorts() const { return m_recipesWithExtraPorts; }
    bool machineHasExtraPorts(uint32_t machineIdx) const {
        return machineIdx < m_machineHasExtraPorts.size() && m_machineHasExtraPorts[machineIdx] != 0;
    }
    const std::vector<StaticExtraPortResourceMeta>& staticExtraPortResources() const {
        return m_staticExtraPortMeta;
    }
    const std::vector<uint32_t>& dynamicExtraPortMachines() const {
        return m_dynamicExtraPortMachines;
    }
    const std::vector<uint32_t>& staticExtraPortMachinesForResource(std::string_view resourceId) const;

private:
    struct RecipeSpans {
        uint32_t name_off = 0;
        uint32_t name_only_end = 0;
        uint32_t in_off = 0;
        uint32_t out_off = 0;
        uint32_t machine_off = 0;
        uint32_t cat_off = 0;
        uint32_t setup_off = 0;
        uint32_t end_off = 0;
    };

    std::string m_buf;
    std::vector<RecipeSpans> m_spans;

    std::unordered_map<std::string, std::vector<uint32_t>> m_producing;
    std::unordered_map<std::string, std::vector<uint32_t>> m_consuming;

    std::unordered_map<std::string, uint32_t> m_machineIndex;
    std::vector<std::vector<uint32_t>> m_byMachine;
    std::vector<uint32_t> m_recipeMachineOffsets;
    std::vector<uint32_t> m_recipeMachineIndices;

    std::vector<std::string> m_categories;
    std::vector<std::string> m_categoryIconMachineIds;
    std::unordered_map<std::string, uint32_t> m_categoryIndex;
    std::vector<std::vector<uint32_t>> m_byCategory;
    std::vector<int32_t> m_recipeCategoryIdx;

    bool m_hasAnyExtraPorts = false;
    bool m_hasDynamicExtraPortResource = false;
    std::unordered_set<std::string> m_staticExtraPortResources;
    std::string m_staticExtraPortHaystack;
    std::vector<StaticExtraPortResourceMeta> m_staticExtraPortMeta;
    std::unordered_map<std::string, uint32_t> m_staticExtraPortMetaByResId;
    std::vector<uint32_t> m_dynamicExtraPortMachines;
    std::vector<uint8_t> m_machineHasExtraPorts;
    std::vector<uint32_t> m_recipesWithExtraPorts;
};

struct RecipePickerRequest {
    std::string_view raw_query;
    RecipeSearchScope quick_scope = RecipeSearchScope::Any;
    RecipeSearchContextKind context_kind = RecipeSearchContextKind::All;
    std::string_view context_resource_id;
    const EntityVisibility* visibility = nullptr;
    const ResolvedGlobals* globals = nullptr;
    uint64_t globals_revision = 0;

    int active_tab_index = -1; // -1 = All
    std::unordered_map<std::string, std::string> enum_filters;
    std::unordered_map<std::string, RecipePickerTristate> tristate_filters;
    std::unordered_map<std::string, RecipePickerRangeValue> range_filters;

    RecipePickerSortKind sort_kind = RecipePickerSortKind::Relevance;
    int custom_sort_index = -1;
    bool sort_descending = false;
};

struct RecipeSearchStats {
    size_t filter_eval_runs = 0;
    size_t sort_eval_runs = 0;
    size_t custom_tab_eval_runs = 0;
    size_t extra_ports_eval_runs = 0;
    size_t fast_path_runs = 0;
    size_t fallback_eval_runs = 0;
    size_t row_meta_evaluations = 0;
};

// Stateful incremental filter, lazy expression cache, tab counter, and visible-row row_meta
// evaluator over a RecipeSearchIndex (REV-4).
class RecipeSearchState {
public:
    // Full GameData-driven update: multi-token/prefix search, pack filters, tabs, and sorting.
    // Returns true if the displayed results vector changed.
    bool update(
        const GamePackage& pkg,
        const RecipeSearchIndex& index,
        const RecipePickerRequest& request);

    // Lightweight update overload (no pack filters/tabs/custom sorts) preserving simple callers.
    bool update(
        const RecipeSearchIndex& index,
        std::string_view rawQuery,
        RecipeSearchContextKind contextKind = RecipeSearchContextKind::All,
        std::string_view contextResourceId = {},
        const EntityVisibility* visibility = nullptr);

    // Evaluates `pkg.recipe_picker.row_meta` for a single visible row (cached by recipeIdx &
    // globals revision). Never invoked during RecipeSearchIndex::build() or update().
    const std::vector<EvaluatedRecipeRowMeta>& evaluateVisibleRowMeta(
        const GamePackage& pkg,
        uint32_t recipeIdx,
        const ResolvedGlobals* globals = nullptr,
        uint64_t globalsRevision = 0);

    // Evaluates active profile `extra_ports` for a single visible row & machine (cached by
    // (recipeIdx, machineId) & globals revision). Returns an empty vector when the package or
    // machine has no active extra ports.
    const std::vector<EvaluatedPort>& evaluateVisibleExtraPorts(
        const GamePackage& pkg,
        const RecipeSearchIndex& index,
        uint32_t recipeIdx,
        const std::string& machineId,
        const ResolvedGlobals* globals = nullptr,
        uint64_t globalsRevision = 0);

    // Returns the first visible compatible machine ID for `recipeIdx` that yields an active
    // extra port matching `(contextKind, resourceId)` (or empty if none / static ports suffice).
    std::string findCompatibleMachineForContext(
        const GamePackage& pkg,
        const RecipeSearchIndex& index,
        uint32_t recipeIdx,
        RecipeSearchContextKind contextKind,
        std::string_view resourceId,
        const ResolvedGlobals* globals = nullptr,
        uint64_t globalsRevision = 0,
        const EntityVisibility* visibility = nullptr);

    // Clears query/selection state while optionally keeping lazy pack expression caches warm.
    void reset();
    // Clears all state including lazy expression and row_meta caches.
    void clearAllCaches();

    const std::vector<uint32_t>& results() const { return m_results; }
    const std::vector<uint32_t>& preTabResults() const { return m_preTabResults; }
    size_t preTabMatchCount() const { return m_preTabResults.size(); }

    // Live match counts for the effective tab mode (indexed 0..tabCount-1).
    const std::vector<size_t>& tabCounts() const { return m_tabCounts; }
    RecipePickerTabMode effectiveTabMode() const { return m_effectiveTabMode; }
    bool hasTabs() const { return m_hasTabs; }

    bool lastSearchWasIncremental() const { return m_lastSearchWasIncremental; }
    size_t lastCandidateCount() const { return m_lastCandidateCount; }
    const std::string& lastQueryLower() const { return m_lastQuery.normalized; }
    const ParsedRecipeQuery& lastParsedQuery() const { return m_lastQuery; }

    const RecipeSearchStats& stats() const { return m_stats; }
    void resetStats() { m_stats = RecipeSearchStats{}; }

private:
    struct CachedMask {
        bool valid = false;
        bool depends_on_globals = false;
        uint64_t globals_revision = 0;
        std::vector<uint8_t> mask;
    };

    struct CachedNumbers {
        bool valid = false;
        bool depends_on_globals = false;
        uint64_t globals_revision = 0;
        std::vector<double> values;
    };

    struct ExtraPortResourceInfo {
        std::string resource_id;
        std::string lower_name;
        std::string lower_id;
    };

    struct RecipeExtraPortEntry {
        uint32_t res_slot = 0;    // Index into CachedExtraPorts::resources
        uint32_t machine_idx = 0; // Earliest compatible machine index in pkg.machines
        bool is_input = true;
        double amount_per_craft = 0.0;
    };

    struct RawRecipeExtraPort {
        uint32_t recipe_idx = 0;
        uint32_t res_slot = 0;
        uint32_t machine_idx = 0;
        bool is_input = true;
        double amount_per_craft = 0.0;
    };

    struct CachedExtraPorts {
        bool valid = false;
        uint64_t globals_revision = 0;
        bool had_visibility_filter = false;
        uint64_t visibility_revision = 0;
        std::vector<uint8_t> machine_evaluated;
        std::vector<RawRecipeExtraPort> raw_entries;
        std::vector<ExtraPortResourceInfo> resources;
        std::unordered_map<std::string, uint32_t> resource_slot_by_id;
        std::unordered_map<std::string, std::vector<uint32_t>> producing;
        std::unordered_map<std::string, std::vector<uint32_t>> consuming;
        // Flat CSR table indexed by recipeIdx (size == recipeCount + 1 when non-empty):
        // entries for recipeIdx live in flat_entries[recipe_offsets[recipeIdx]..recipe_offsets[recipeIdx + 1]).
        std::vector<uint32_t> recipe_offsets;
        std::vector<RecipeExtraPortEntry> flat_entries;
    };

    void ensureCachePackage(const GamePackage& pkg, const RecipeSearchIndex& index);
    void ensureExtraPortsCache(
        const GamePackage& pkg,
        const RecipeSearchIndex& index,
        const ResolvedGlobals& globals,
        uint64_t globalsRevision,
        const EntityVisibility* visibility,
        std::string_view contextResourceId,
        const ParsedRecipeQuery* query);
    bool matchesQueryWithExtraPorts(
        const RecipeSearchIndex& index,
        uint32_t recipeIdx,
        const ParsedRecipeQuery& query,
        const std::vector<uint8_t>& tokenExtraResMatch) const;
    double effectiveContextResourceQuantity(
        const GamePackage& pkg,
        uint32_t recipeIdx,
        RecipeSearchContextKind contextKind,
        std::string_view resourceId,
        bool useExtraPorts) const;
    const std::vector<uint8_t>& ensureCustomTabMask(
        const GamePackage& pkg,
        size_t tabIdx,
        const ResolvedGlobals& globals,
        uint64_t globalsRevision);
    const std::vector<uint8_t>& ensureEnumFilterMask(
        const GamePackage& pkg,
        size_t filterIdx,
        const std::string& optionKey,
        const ResolvedGlobals& globals,
        uint64_t globalsRevision);
    const std::vector<uint8_t>& ensureTristateFilterMask(
        const GamePackage& pkg,
        size_t filterIdx,
        const ResolvedGlobals& globals,
        uint64_t globalsRevision);
    const std::vector<double>& ensureRangeFilterValues(
        const GamePackage& pkg,
        size_t filterIdx,
        const ResolvedGlobals& globals,
        uint64_t globalsRevision);
    const std::vector<double>& ensureCustomSortValues(
        const GamePackage& pkg,
        size_t sortIdx,
        const ResolvedGlobals& globals,
        uint64_t globalsRevision);
    const std::vector<uint32_t>& ensureNameSortRank(const GamePackage& pkg);

    const GamePackage* m_cachePkg = nullptr;
    size_t m_cacheRecipeCount = 0;

    // Lazy expression caches (populated only on first activation of each feature)
    std::vector<CachedMask> m_customTabMasks;
    std::vector<std::unordered_map<std::string, CachedMask>> m_enumFilterMasks;
    std::vector<CachedMask> m_tristateFilterMasks;
    std::vector<CachedNumbers> m_rangeFilterValues;
    std::vector<CachedNumbers> m_customSortValues;
    std::vector<uint32_t> m_nameSortRank;

    // Visible-row-only row_meta & extra_ports caches (bounded size)
    const GamePackage* m_rowMetaPkg = nullptr;
    uint64_t m_rowMetaGlobalsRev = 0;
    std::unordered_map<uint32_t, std::vector<EvaluatedRecipeRowMeta>> m_rowMetaCache;
    const GamePackage* m_visibleExtraPortsPkg = nullptr;
    uint64_t m_visibleExtraPortsGlobalsRev = 0;
    std::unordered_map<std::string, std::vector<EvaluatedPort>> m_visibleExtraPortsCache;

    // Lazy package-wide active extra_ports index (populated only when needed by context/query)
    CachedExtraPorts m_extraPorts;

    // Previous query & stage state
    const RecipeSearchIndex* m_lastIndex = nullptr;
    size_t m_lastRecipeCount = 0;
    bool m_initialized = false;
    bool m_lastHadVisibilityFilter = false;
    uint64_t m_lastVisibilityRevision = 0;
    uint64_t m_lastGlobalsRevision = 0;
    bool m_lastUsedExtraPorts = false;
    ParsedRecipeQuery m_lastQuery;
    RecipeSearchScope m_lastQuickScope = RecipeSearchScope::Any;
    RecipeSearchContextKind m_lastContextKind = RecipeSearchContextKind::All;
    std::string m_lastContextResourceId;
    std::unordered_map<std::string, std::string> m_lastEnumFilters;
    std::unordered_map<std::string, RecipePickerTristate> m_lastTristateFilters;
    std::unordered_map<std::string, RecipePickerRangeValue> m_lastRangeFilters;

    int m_lastActiveTabIndex = -1;
    RecipePickerSortKind m_lastSortKind = RecipePickerSortKind::Relevance;
    int m_lastCustomSortIndex = -1;
    bool m_lastSortDescending = false;

    bool m_hasTabs = false;
    RecipePickerTabMode m_effectiveTabMode = RecipePickerTabMode::ByMachine;
    std::vector<uint32_t> m_preTabResults;
    std::vector<size_t> m_tabCounts;
    std::vector<uint32_t> m_results;

    bool m_lastSearchWasIncremental = false;
    size_t m_lastCandidateCount = 0;
    RecipeSearchStats m_stats;
};

} // namespace gamedata

#endif // RECIPESEARCHINDEX_H
