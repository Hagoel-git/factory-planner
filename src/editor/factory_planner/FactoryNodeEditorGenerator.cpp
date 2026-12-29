#define IMGUI_DEFINE_MATH_OPERATORS
#include "FactoryNodeEditor.h"
#include "FactoryNodeEditorInternal.h"
#include "imgui.h"
#include "imgui_internal.h"
#include "imgui_node_editor.h"

#include <GLFW/glfw3.h>
#include <algorithm>
#include <atomic>
#include <cfloat>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "common/IdUtils.h"
#include "common/NumberFormat.h"
#include "core/data/NodeEvaluator.h"
#include "core/expr/UserMathExpr.h"
#include "core/graph/GridSnap.h"
#include "core/graph/NodeLayout.h"
#include "core/graph/ProductionGenerator.h"
#include "core/graph/ScopedTotals.h"
#include "core/graph/SubgraphView.h"
#include "core/graph/WireGeometry.h"
#include "editor/Theme.h"
#include "editor/widgets/MathInput.h"
#include "editor/widgets/VectorIcons.h"
#include "services/FontRegistry.h"
#include "services/IconCache.h"
#include "services/NotificationManager.h"
#include "services/SettingsManager.h"

namespace ed = ax::NodeEditor;
using namespace factory_editor_internal;

namespace {

constexpr float kPreviewMinZoom = 0.15f;
constexpr float kPreviewMaxZoom = 2.0f;
constexpr float kPreviewFitMaxZoom = 1.20f;
constexpr float kPreviewFitPadding = 48.0f;

std::vector<LinearMetricInfo> discoverLinearMetricsFast(const gamedata::GamePackage& pkg) {
    std::unordered_set<std::string> linearIds;
    for (const auto& prof : pkg.profiles) {
        for (const auto& [mid, entry] : prof.metrics) {
            if (entry.form == gamedata::MetricFormKind::PerMachine ||
                entry.form == gamedata::MetricFormKind::PerCraft) {
                linearIds.insert(mid);
            }
        }
    }
    for (const auto& rec : pkg.recipes) {
        if (!rec.overrides.has_any) continue;
        for (const auto& [mid, entry] : rec.overrides.metrics) {
            if (entry.form == gamedata::MetricFormKind::PerMachine ||
                entry.form == gamedata::MetricFormKind::PerCraft) {
                linearIds.insert(mid);
            }
        }
    }
    std::vector<LinearMetricInfo> out;
    for (const auto& mdef : pkg.metrics) {
        if (linearIds.count(mdef.id) > 0) {
            out.push_back(LinearMetricInfo{
                mdef.id,
                mdef.label.empty() ? mdef.id : mdef.label,
                mdef.unit
            });
        }
    }
    return out;
}

double rateUnitMultiplier(const gamedata::GamePackage& pkg, gamedata::RateUnit unit) {
    return pkg.toDisplayRate(1.0, unit);
}

std::string buildResourceRateEditExpr(
    const FactoryGraph& graph,
    std::string_view resourceId,
    const std::string& storedExpr,
    gamedata::RateUnit storedUnit,
    double canonicalRatePerSec) {
    const auto& pkg = graph.getGameData();
    const gamedata::RateUnit activeUnit = graph.getRateUnit();
    if (!storedExpr.empty()) {
        if (pkg.isResourceRateInvariant(resourceId) || storedUnit == activeUnit) {
            return storedExpr;
        }
        return expr::rewriteScaledExpr(
            storedExpr,
            rateUnitMultiplier(pkg, storedUnit),
            rateUnitMultiplier(pkg, activeUnit));
    }
    const double disp = graph.toResourceDisplayRate(resourceId, canonicalRatePerSec);
    return expr::formatNumberAsFormula(disp);
}

ImU32 toU32Alpha(const ImVec4& col, float alphaScale = 1.0f) {
    return ImGui::ColorConvertFloat4ToU32(
        ImVec4(col.x, col.y, col.z, std::clamp(col.w * alphaScale, 0.0f, 1.0f)));
}

ImVec2 calcFontTextSize(ImFont* font, float size, std::string_view text) {
    if (!font || text.empty()) return ImVec2(0.0f, size);
    return font->CalcTextSizeA(size, FLT_MAX, 0.0f, text.data(), text.data() + text.size());
}

std::string truncateForFontSize(ImFont* font, float size, const std::string& text, float maxW) {
    if (!font || maxW <= 0.0f || text.empty()) return {};
    if (calcFontTextSize(font, size, text).x <= maxW) return text;
    const char* ellipsis = "...";
    const float ellW = calcFontTextSize(font, size, ellipsis).x;
    if (ellW >= maxW) return ellipsis;
    const float budget = maxW - ellW;
    size_t lo = 0;
    size_t hi = text.size();
    while (lo < hi) {
        const size_t mid = lo + (hi - lo + 1) / 2;
        if (calcFontTextSize(font, size, std::string_view(text.data(), mid)).x <= budget) {
            lo = mid;
        } else {
            hi = mid - 1;
        }
    }
    return text.substr(0, lo) + ellipsis;
}

const char* byproductPolicyLabel(GeneratorByproductPolicy p) {
    switch (p) {
        case GeneratorByproductPolicy::AllowWithPenalty: return "Allow (Minimize Excess)";
        case GeneratorByproductPolicy::MinimizeStrict:   return "Minimize Strictly";
        case GeneratorByproductPolicy::ForbidExcess:     return "Forbid Excess";
    }
    return "Allow (Minimize Excess)";
}

const char* blacklistKindLabel(GeneratorBlacklistKind k) {
    switch (k) {
        case GeneratorBlacklistKind::Recipe:        return "Recipe";
        case GeneratorBlacklistKind::Machine:       return "Machine";
        case GeneratorBlacklistKind::ResourceInput: return "Input=0";
    }
    return "Item";
}

const char* milpStatusDisplayLabel(GeneratorMilpStatus st) {
    switch (st) {
        case GeneratorMilpStatus::Optimal:           return "Optimal";
        case GeneratorMilpStatus::FeasibleTimeLimit: return "Feasible (time-limited)";
        case GeneratorMilpStatus::FallbackToLp:      return "LP fallback";
        case GeneratorMilpStatus::Skipped:           return "Continuous LP";
    }
    return "Unknown";
}

// Collect concise visible parameter summary for Preview Graph tooltips/popovers:
// shows all visible Enum parameters (e.g. auto-selected voltage tiers) plus any
// visible non-default parameters so Pareto tier selection & overrides are transparent.
std::vector<std::pair<std::string, std::string>> collectPreviewNodeParamSummary(
    const GameData& pkg,
    const FactoryGraph& pGraph,
    const Node& node) {
    std::vector<std::pair<std::string, std::string>> out;
    if (node.isVirtualTerminal()) return out;
    const Machine* mach = pkg.findMachine(node.machine_key);
    if (!mach) return out;
    const gamedata::Profile* prof = pkg.findProfile(mach->profile);
    if (!prof || prof->params.empty()) return out;
    const gamedata::NodeEval* eval = pGraph.getNodeEval(node.id);
    if (!eval) return out;

    for (const std::string& pid : prof->params) {
        if (out.size() >= 6) break;
        auto visIt = eval->param_visible.find(pid);
        if (visIt != eval->param_visible.end() && !visIt->second) continue;
        const gamedata::ParameterDef* pdef = pkg.findParameter(pid);
        if (!pdef) continue;
        auto valIt = eval->resolved_params.find(pid);
        if (valIt == eval->resolved_params.end()) continue;
        const gamedata::ParamValue& pv = valIt->second;
        const std::string pLabel = pdef->label.empty() ? pdef->id : pdef->label;

        switch (pdef->type) {
            case gamedata::ParameterType::Enum: {
                if (!pv.isString() || pv.asString().empty()) break;
                const gamedata::OptionSet* oset = pkg.findOptionSet(pdef->option_set);
                const gamedata::OptionDef* opt = oset ? oset->findOption(pv.asString()) : nullptr;
                const std::string valLbl = (opt && !opt->label.empty()) ? opt->label : pv.asString();
                out.emplace_back(pLabel, valLbl);
                break;
            }
            case gamedata::ParameterType::Bool: {
                if (!pv.isBool()) break;
                const bool defB = pdef->has_default && pdef->default_value.isBool()
                    ? pdef->default_value.asBool()
                    : false;
                if (pv.asBool() != defB) {
                    out.emplace_back(pLabel, pv.asBool() ? "On" : "Off");
                }
                break;
            }
            case gamedata::ParameterType::Number:
            case gamedata::ParameterType::Int: {
                if (!pv.isNumber()) break;
                const double defN = pdef->has_default && pdef->default_value.isNumber()
                    ? pdef->default_value.asNumber()
                    : 0.0;
                if (std::abs(pv.asNumber() - defN) > 1e-6) {
                    std::string numStr = numfmt::formatNumber(pv.asNumber(), pGraph.getDisplayPrecision());
                    if (!pdef->unit.empty()) numStr += " " + pdef->unit;
                    out.emplace_back(pLabel, std::move(numStr));
                }
                break;
            }
            case gamedata::ParameterType::ResourceChoice: {
                if (!pv.isString() || pv.asString().empty()) break;
                const std::string defR = pdef->has_default && pdef->default_value.isString()
                    ? pdef->default_value.asString()
                    : std::string{};
                if (pv.asString() != defR) {
                    const Resource* r = pkg.findResource(pv.asString());
                    out.emplace_back(pLabel, (r && !r->name.empty()) ? r->name : pv.asString());
                }
                break;
            }
            case gamedata::ParameterType::Slots: {
                if (!pv.isSlots()) break;
                std::string joined;
                const gamedata::OptionSet* oset = pkg.findOptionSet(pdef->option_set);
                for (const auto& sl : pv.asSlots()) {
                    if (!sl.has_value() || sl->empty()) continue;
                    const gamedata::OptionDef* opt = oset ? oset->findOption(*sl) : nullptr;
                    const std::string lbl = (opt && !opt->label.empty()) ? opt->label : *sl;
                    if (!joined.empty()) joined += ", ";
                    joined += lbl;
                }
                if (!joined.empty()) {
                    out.emplace_back(pLabel, std::move(joined));
                }
                break;
            }
        }
    }
    return out;
}

} // namespace

// ============================================================================
// FactoryNodeEditor::GeneratorPanelState (Per-Tab State)
// ============================================================================

struct FactoryNodeEditor::GeneratorPanelState {
    // Request & UI options
    GeneratorRequest req;
    bool auto_regenerate = true;
    bool wrap_as_subgraph = true;
    bool stamp_with_cursor = false;
    bool async_enabled = true;

    // Last solve result & cached summary totals
    std::optional<GeneratorResult> last_result;
    ScopedTotalsResult preview_totals;
    std::vector<gamedata::PanelSectionDef> preview_totals_defs;
    bool preview_totals_valid = false;
    uint64_t result_generation = 0;

    // Cached pack metadata & CatalogIncidenceIndex
    const GameData* cached_meta_pkg_ptr = nullptr;
    uint64_t cached_meta_globals_rev = 0;
    std::vector<LinearMetricInfo> linear_metrics;

    std::shared_ptr<const CatalogIncidenceIndex> cached_index;
    const GameData* cached_index_pkg_ptr = nullptr;
    uint64_t cached_index_globals_rev = 0;

    // 50k-ready Resource Picker search cache
    struct ResourceSearchEntry {
        uint32_t res_idx = 0;
        std::string id;
        std::string name;
        std::string id_lower;
        std::string name_lower;
    };
    const GameData* cached_res_pkg_ptr = nullptr;
    std::vector<ResourceSearchEntry> all_resources;
    std::vector<uint32_t> filtered_res_indices;
    std::string last_res_query;
    int last_res_filter_mode = -1; // 0=All, 1=Raw, 2=Intermediates
    uint64_t last_res_index_gen = 0;
    uint64_t cached_index_gen = 0;
    char res_picker_search[160] = "";
    int res_picker_filter_mode = 0;
    int res_picker_highlight = 0;
    bool res_picker_scroll_to_highlight = false;
    bool res_picker_focus_search = false;
    bool res_picker_for_target = true;

    // Async generation worker
    struct AsyncShared {
        std::mutex mutex;
        std::condition_variable cv;
        bool done = false;
        bool cancelled = false;
        GeneratorResult result;
        std::shared_ptr<const CatalogIncidenceIndex> built_index;
        const GameData* index_pkg_ptr = nullptr;
        uint64_t index_globals_rev = 0;
        uint64_t solved_globals_rev = 0;
    };
    struct AsyncJob {
        uint64_t id = 0;
        uint64_t globals_rev = 0;
        std::shared_ptr<std::atomic<bool>> cancel_flag;
        std::shared_ptr<AsyncShared> shared;
        std::thread worker;
    };
    std::unique_ptr<AsyncJob> active_job;
    std::vector<std::unique_ptr<AsyncJob>> cancelling_jobs;
    bool pending_regen = false;
    uint64_t next_job_id = 1;
    uint64_t last_solved_globals_rev = 0;

    // Widget edit sessions
    std::unordered_map<std::string, MathEditSession> target_math_sessions;
    std::unordered_map<std::string, MathEditSession> input_math_sessions;
    std::unordered_map<std::string, MathEditSession> param_math_sessions;
    MathEditSession popover_cap_math_session;
    std::unordered_map<std::string, std::pair<std::string, std::string>> range_filter_bufs;

    // Interactive Preview Canvas camera & cached geometry
    Vec2 preview_pan{0.0f, 0.0f};
    float preview_zoom = 1.0f;
    bool preview_fit_requested = true;
    bool preview_lmb_panning = false;
    bool preview_rmb_dragged = false;
    float config_pane_width = 308.0f;
    float stacked_config_ratio = 0.48f;
    bool open_res_picker_popup = false;

    struct PreviewPinCache {
        uint64_t port_id = 0;
        PinRowGeometry geom;
    };
    struct PreviewNodeCache {
        uint64_t node_id = 0;
        NodeLayout layout;
        gamedata::ResolvedNodeIcon resolved_icon;
        bool has_resolved_icon = false;
        bool has_in_glyph = false;
        bool has_out_glyph = false;
        std::vector<PreviewPinCache> in_pins;
        std::vector<PreviewPinCache> out_pins;
    };
    struct PreviewWireCache {
        uint64_t conn_id = 0;
        WirePath path;
        FlowLabelAnchor label_anchor;
        std::string label_text;
        WireState state = WireState::OK;
    };
    uint64_t preview_cache_result_gen = 0;
    NodeDensity preview_cache_density = NodeDensity::Default;
    LinkStyle preview_cache_link_style = LinkStyle::Bezier;
    gamedata::RateUnit preview_cache_rate_unit = gamedata::RateUnit::PerMinute;
    numfmt::DisplayPrecision preview_cache_precision = numfmt::DisplayPrecision::Auto;
    std::vector<PreviewNodeCache> preview_nodes;
    std::unordered_map<uint64_t, size_t> preview_node_index;
    std::vector<PreviewWireCache> preview_wires;
    Rect preview_node_bounds{};
    Rect preview_content_bounds{};
    bool preview_has_bounds = false;

    // Re-entrancy guard: defers auto-regeneration triggered during drawGeneratorPanel() until frame end
    bool in_panel_draw = false;
    bool pending_draw_regen = false;

    // Preview node click popover & Alternate Recipes sub-view
    uint64_t clicked_preview_node_id = static_cast<uint64_t>(-1);
    bool open_preview_node_popover = false;
    bool show_alternates_browser = false;
    std::string alternates_resource_id;
    std::vector<uint32_t> alternates_recipe_indices;

    // Inline Undo Toast Banner (G5)
    struct UndoBanner {
        bool visible = false;
        GeneratorBlacklistEntry entry;
        std::string message;
    };
    UndoBanner undo_banner;

    // Blacklist tab filter (0=All, 1=Recipes, 2=Machines, 3=Inputs), quick machine picker & presets
    int blacklist_filter = 0;
    bool open_machine_blacklist_popup = false;
    bool machine_bl_focus_search = false;
    char machine_bl_search[128] = "";
    bool open_blacklist_presets_popup = false;
    bool preset_name_focus = false;
    char preset_name_buf[128] = "";

    // Cursor Ghost Stamp state (G6)
    bool stamp_active = false;
    bool stamp_wrap_as_subgraph = true;
    struct PendingStampCommit {
        bool pending = false;
        Vec2 anchor{0.0f, 0.0f};
        bool wrap_as_subgraph = true;
        bool keep_stamp_active = false;
    };
    PendingStampCommit pending_stamp_commit;
    std::string stamp_subgraph_name;
    Vec2 stamp_ghost_size{180.0f, 96.0f};
    std::vector<Rect> stamp_flat_node_rects; // Relative to preview_bounds.min
    std::vector<std::vector<Vec2>> stamp_flat_wire_polylines; // Relative to preview_bounds.min
    std::vector<std::string> stamp_sg_in_resources;
    std::vector<std::string> stamp_sg_out_resources;

    void invalidatePreviewCache() {
        preview_cache_result_gen = 0;
        preview_nodes.clear();
        preview_node_index.clear();
        preview_wires.clear();
        preview_has_bounds = false;
    }

    void clearStamp() {
        stamp_active = false;
        pending_stamp_commit = PendingStampCommit{};
        stamp_flat_node_rects.clear();
        stamp_flat_wire_polylines.clear();
        stamp_sg_in_resources.clear();
        stamp_sg_out_resources.clear();
        stamp_subgraph_name.clear();
    }

    void ensurePackMetaFresh(const FactoryGraph& graph);
    void applyResult(GeneratorResult&& res, uint64_t solvedGlobalsRev);
    void rebuildPreviewRenderCacheIfNeeded(NodeDensity density, LinkStyle linkStyle);
};

// ============================================================================
// Lifecycle, Async Worker & Public Generator APIs
// ============================================================================

void FactoryNodeEditor::GeneratorPanelStateDeleter::operator()(GeneratorPanelState* p) const {
    delete p;
}

FactoryNodeEditor::GeneratorPanelState& FactoryNodeEditor::ensureGeneratorState() {
    if (!m_generator) {
        m_generator.reset(new GeneratorPanelState());
    }
    return *m_generator;
}

void FactoryNodeEditor::shutdownGeneratorWorker() {
    if (!m_generator) return;
    auto& st = *m_generator;
    st.clearStamp();
    st.pending_regen = false;
    if (st.active_job) {
        if (st.active_job->cancel_flag) {
            st.active_job->cancel_flag->store(true, std::memory_order_relaxed);
        }
        if (st.active_job->worker.joinable()) {
            st.active_job->worker.join();
        }
        st.active_job.reset();
    }
    for (auto& job : st.cancelling_jobs) {
        if (job && job->cancel_flag) {
            job->cancel_flag->store(true, std::memory_order_relaxed);
        }
        if (job && job->worker.joinable()) {
            job->worker.join();
        }
    }
    st.cancelling_jobs.clear();
}

void FactoryNodeEditor::resetGeneratorStateForNewPack() {
    if (!m_generator) return;
    shutdownGeneratorWorker();
    const bool keepAsync = m_generator->async_enabled;
    const bool keepAutoRegen = m_generator->auto_regenerate;
    const bool keepWrap = m_generator->wrap_as_subgraph;
    const bool keepStampOpt = m_generator->stamp_with_cursor;
    m_generator.reset(new GeneratorPanelState());
    m_generator->async_enabled = keepAsync;
    m_generator->auto_regenerate = keepAutoRegen;
    m_generator->wrap_as_subgraph = keepWrap;
    m_generator->stamp_with_cursor = keepStampOpt;
}

void FactoryNodeEditor::GeneratorPanelState::ensurePackMetaFresh(const FactoryGraph& graph) {
    auto& st = *this;
    const GameData* pkgPtr = &graph.getGameData();
    const uint64_t globRev = graph.getGlobalsRevision();
    if (st.cached_meta_pkg_ptr != pkgPtr || st.cached_meta_globals_rev != globRev) {
        st.linear_metrics = discoverLinearMetricsFast(*pkgPtr);
        st.cached_meta_pkg_ptr = pkgPtr;
        st.cached_meta_globals_rev = globRev;

        // Invalidate globals-dependent CatalogIncidenceIndex and derived UI caches immediately
        if (st.cached_index &&
            (st.cached_index_pkg_ptr != pkgPtr || st.cached_index_globals_rev != globRev)) {
            st.cached_index.reset();
            st.cached_index_pkg_ptr = nullptr;
            st.cached_index_globals_rev = 0;
            ++st.cached_index_gen;
        }
        st.show_alternates_browser = false;
        st.alternates_recipe_indices.clear();
        st.clearStamp();

        // If selected objective metric is no longer available in this pack, reset gracefully
        if (st.req.objective == GeneratorObjectiveKind::MinimizeMetric) {
            bool found = false;
            for (const auto& m : st.linear_metrics) {
                if (m.metric_id == st.req.objective_metric_id) {
                    found = true;
                    break;
                }
            }
            if (!found) {
                st.req.objective = GeneratorObjectiveKind::Balanced;
                st.req.objective_metric_id.clear();
            }
        }
    }
    if (st.cached_res_pkg_ptr != pkgPtr) {
        st.cached_res_pkg_ptr = pkgPtr;
        st.all_resources.clear();
        st.all_resources.reserve(pkgPtr->resources.size());
        for (uint32_t i = 0; i < pkgPtr->resources.size(); ++i) {
            const auto& r = pkgPtr->resources[i];
            ResourceSearchEntry e;
            e.res_idx = i;
            e.id = r.id;
            e.name = r.name.empty() ? r.id : r.name;
            e.id_lower = toLowerAsciiLocal(e.id);
            e.name_lower = toLowerAsciiLocal(e.name);
            st.all_resources.push_back(std::move(e));
        }
        std::sort(st.all_resources.begin(), st.all_resources.end(),
                  [](const auto& a, const auto& b) {
                      if (a.name_lower != b.name_lower) return a.name_lower < b.name_lower;
                      return a.id_lower < b.id_lower;
                  });
        st.last_res_query = "\x01"; // Force filter refresh
    }
}

void FactoryNodeEditor::GeneratorPanelState::applyResult(
    GeneratorResult&& res,
    uint64_t solvedGlobalsRev) {
    auto& st = *this;
    st.last_result = std::move(res);
    ++st.result_generation;
    st.invalidatePreviewCache();
    st.preview_fit_requested = true;
    st.preview_totals_valid = false;
    st.last_solved_globals_rev = solvedGlobalsRev;

    if (st.last_result->status == GeneratorStatus::Success &&
        st.last_result->preview_graph && st.last_result->preview_solver) {
        st.preview_totals_defs = resolveTotalsSections(st.last_result->preview_graph->getGameData());
        st.preview_totals = computeScopedTotals(
            *st.last_result->preview_graph,
            *st.last_result->preview_solver,
            TotalsScope::Project,
            {},
            st.preview_totals_defs);
        st.preview_totals_valid = true;
    }
}

void FactoryNodeEditor::GeneratorPanelState::rebuildPreviewRenderCacheIfNeeded(
    NodeDensity density,
    LinkStyle linkStyle) {
    auto& st = *this;
    if (!st.last_result || st.last_result->status != GeneratorStatus::Success ||
        !st.last_result->preview_graph || !st.last_result->preview_solver) {
        st.invalidatePreviewCache();
        return;
    }

    const FactoryGraph& pGraph = *st.last_result->preview_graph;
    const FactorySolver& pSolver = *st.last_result->preview_solver;
    const gamedata::RateUnit rateUnit = pGraph.getRateUnit();
    const numfmt::DisplayPrecision precision = pGraph.getDisplayPrecision();

    if (st.preview_cache_result_gen == st.result_generation &&
        st.preview_cache_density == density &&
        st.preview_cache_link_style == linkStyle &&
        st.preview_cache_rate_unit == rateUnit &&
        st.preview_cache_precision == precision) {
        return;
    }

    st.preview_nodes.clear();
    st.preview_node_index.clear();
    st.preview_wires.clear();
    st.preview_has_bounds = false;

    const auto& pkg = pGraph.getGameData();
    const auto& nodes = pGraph.getNodes();
    st.preview_nodes.reserve(nodes.size());

    std::unordered_map<uint64_t, Vec2> pinWorldPos;
    std::unordered_map<uint64_t, Rect> nodeBoundsById;
    pinWorldPos.reserve(pGraph.getPorts().size());
    nodeBoundsById.reserve(nodes.size());

    for (const Node& node : nodes) {
        PreviewNodeCache entry;
        entry.node_id = node.id;

        const gamedata::NodeEval* eval = pGraph.getNodeEval(node.id);
        const gamedata::NodeMetricsResult* metrics = pSolver.getNodeMetrics(node.id);
        gamedata::EvaluatedNodeView nodeView;
        bool hasNodeView = false;
        if (!node.isVirtualTerminal() && !node.is_unresolved &&
            density != NodeDensity::Minimal && eval != nullptr) {
            const double solvedCrafts = (eval->craft_time_s > 1e-9)
                ? (node.machine_count / eval->craft_time_s)
                : 0.0;
            nodeView = gamedata::evaluateNodeView(
                pkg, node.machine_key, node.selected_recipe_key,
                *eval, metrics, node.machine_count, solvedCrafts,
                pGraph.getResolvedGlobals());
            hasNodeView = true;
        }

        if (!node.isVirtualTerminal() && eval != nullptr && pkg.findMachine(node.machine_key) != nullptr) {
            entry.resolved_icon = gamedata::resolveNodeIcon(
                pkg, node.machine_key, *eval, node.selected_recipe_key, &pGraph.getResolvedGlobals());
            entry.has_resolved_icon = true;
        }

        entry.has_in_glyph = nodeSideHasConstraintGlyph(pGraph, node, true);
        entry.has_out_glyph = nodeSideHasConstraintGlyph(pGraph, node, false);
        entry.layout = computeNodeLayout(
            node, pkg, density, eval,
            hasNodeView ? &nodeView : nullptr,
            entry.has_in_glyph, entry.has_out_glyph);

        const Vec2 origin = node.position.isFinite() ? node.position : Vec2{0.0f, 0.0f};
        const Rect nodeRect{origin, Vec2{origin.x + entry.layout.size.x, origin.y + entry.layout.size.y}};
        nodeBoundsById[node.id] = nodeRect;
        if (!st.preview_has_bounds) {
            st.preview_node_bounds = nodeRect;
            st.preview_content_bounds = nodeRect;
            st.preview_has_bounds = true;
        } else {
            st.preview_node_bounds.min.x = std::min(st.preview_node_bounds.min.x, nodeRect.min.x);
            st.preview_node_bounds.min.y = std::min(st.preview_node_bounds.min.y, nodeRect.min.y);
            st.preview_node_bounds.max.x = std::max(st.preview_node_bounds.max.x, nodeRect.max.x);
            st.preview_node_bounds.max.y = std::max(st.preview_node_bounds.max.y, nodeRect.max.y);
            st.preview_content_bounds = st.preview_node_bounds;
        }

        if (entry.layout.isTerminal) {
            if (entry.layout.isTerminalSource && !node.output_ports.empty() && !entry.layout.outputPinRects.empty()) {
                const uint64_t pid = node.output_ports.front();
                const PinRowGeometry g = computePinRowGeometry(
                    entry.layout.outputPinRects.front(), /*isInput=*/false,
                    entry.layout.size.x, /*showLabel=*/false, entry.has_out_glyph);
                pinWorldPos[pid] = Vec2{origin.x + g.socketCenter.x, origin.y + g.socketCenter.y};
                entry.out_pins.push_back({pid, g});
            } else if (!entry.layout.isTerminalSource && !node.input_ports.empty() && !entry.layout.inputPinRects.empty()) {
                const uint64_t pid = node.input_ports.front();
                const PinRowGeometry g = computePinRowGeometry(
                    entry.layout.inputPinRects.front(), /*isInput=*/true,
                    entry.layout.size.x, /*showLabel=*/false, entry.has_in_glyph);
                pinWorldPos[pid] = Vec2{origin.x + g.socketCenter.x, origin.y + g.socketCenter.y};
                entry.in_pins.push_back({pid, g});
            }
        } else {
            size_t inIdx = 0;
            for (uint64_t pid : node.input_ports) {
                const Port* p = pGraph.getPort(pid);
                if (!p || !p->active || p->resource_key.empty() || !pkg.findResource(p->resource_key)) continue;
                if (inIdx >= entry.layout.inputPinRects.size()) break;
                const PinRowGeometry g = computePinRowGeometry(
                    entry.layout.inputPinRects[inIdx++], /*isInput=*/true,
                    entry.layout.size.x, entry.layout.showResourceNames, entry.has_in_glyph);
                pinWorldPos[pid] = Vec2{origin.x + g.socketCenter.x, origin.y + g.socketCenter.y};
                entry.in_pins.push_back({pid, g});
            }
            size_t outIdx = 0;
            for (uint64_t pid : node.output_ports) {
                const Port* p = pGraph.getPort(pid);
                if (!p || !p->active || p->resource_key.empty() || !pkg.findResource(p->resource_key)) continue;
                if (outIdx >= entry.layout.outputPinRects.size()) break;
                const PinRowGeometry g = computePinRowGeometry(
                    entry.layout.outputPinRects[outIdx++], /*isInput=*/false,
                    entry.layout.size.x, entry.layout.showResourceNames, entry.has_out_glyph);
                pinWorldPos[pid] = Vec2{origin.x + g.socketCenter.x, origin.y + g.socketCenter.y};
                entry.out_pins.push_back({pid, g});
            }
        }

        st.preview_node_index[node.id] = st.preview_nodes.size();
        st.preview_nodes.push_back(std::move(entry));
    }

    // Build wire paths + stagger + flow label anchors
    const auto& conns = pGraph.getConnections();
    std::vector<LinkTopologyEntry> topoEntries;
    topoEntries.reserve(conns.size());
    auto portOrder = [&](const Node* n, uint64_t pid, bool isIn) -> size_t {
        if (!n) return 0;
        const auto& v = isIn ? n->input_ports : n->output_ports;
        for (size_t i = 0; i < v.size(); ++i) {
            if (v[i] == pid) return i;
        }
        return 0;
    };
    for (const Connection& c : conns) {
        const Port* fp = pGraph.getPort(c.from_port);
        const Port* tp = pGraph.getPort(c.to_port);
        const Node* fn = fp ? pGraph.getNode(fp->node_id) : nullptr;
        const Node* tn = tp ? pGraph.getNode(tp->node_id) : nullptr;
        LinkTopologyEntry e;
        e.connectionId = c.id;
        e.fromPortId = c.from_port;
        e.toPortId = c.to_port;
        e.fromNodeId = fn ? fn->id : 0;
        e.toNodeId = tn ? tn->id : 0;
        e.fromNodeY = fn ? fn->position.y : 0.0f;
        e.toNodeY = tn ? tn->position.y : 0.0f;
        e.fromPortOrder = portOrder(fn, c.from_port, false);
        e.toPortOrder = portOrder(tn, c.to_port, true);
        topoEntries.push_back(e);
    }
    const std::vector<size_t> staggerIndices = wire_geom::computeLinkStaggerIndices(topoEntries);

    st.preview_wires.reserve(conns.size());
    for (size_t ci = 0; ci < conns.size(); ++ci) {
        const Connection& c = conns[ci];
        auto fIt = pinWorldPos.find(c.from_port);
        auto tIt = pinWorldPos.find(c.to_port);
        if (fIt == pinWorldPos.end() || tIt == pinWorldPos.end()) continue;

        PreviewWireCache wc;
        wc.conn_id = c.id;
        wc.state = c.state;
        wc.path = wire_geom::computeWirePath(
            fIt->second, tIt->second,
            Vec2{1.0f, 0.0f}, Vec2{-1.0f, 0.0f},
            c.waypoints, linkStyle, 100.0f);
        wc.label_text = (c.state == WireState::INVALID)
            ? std::string("Mismatch")
            : formatResourceValueWithUnit(pGraph, c.resource_key, c.rate);

        const Port* fp = pGraph.getPort(c.from_port);
        const Port* tp = pGraph.getPort(c.to_port);
        const Rect* fnRect = (fp && nodeBoundsById.count(fp->node_id)) ? &nodeBoundsById[fp->node_id] : nullptr;
        const Rect* tnRect = (tp && nodeBoundsById.count(tp->node_id)) ? &nodeBoundsById[tp->node_id] : nullptr;

        wc.label_anchor = wire_geom::computeFlowLabelAnchor(
            wc.path, c.waypoints,
            ci < staggerIndices.size() ? staggerIndices[ci] : 0u,
            /*zoom=*/1.0f,
            /*minZoom=*/0.0f,
            /*minScreenLengthPx=*/18.0f,
            c.label_waypoint_index,
            Vec2{26.0f, 8.0f},
            fnRect, tnRect);

        // Expand preview bounds by wire waypoints so feedback loops stay inside Fit view
        if (st.preview_has_bounds) {
            st.preview_content_bounds.min.x = std::min(st.preview_content_bounds.min.x, wc.path.bounds.min.x);
            st.preview_content_bounds.min.y = std::min(st.preview_content_bounds.min.y, wc.path.bounds.min.y);
            st.preview_content_bounds.max.x = std::max(st.preview_content_bounds.max.x, wc.path.bounds.max.x);
            st.preview_content_bounds.max.y = std::max(st.preview_content_bounds.max.y, wc.path.bounds.max.y);
        }

        st.preview_wires.push_back(std::move(wc));
    }

    st.preview_cache_result_gen = st.result_generation;
    st.preview_cache_density = density;
    st.preview_cache_link_style = linkStyle;
    st.preview_cache_rate_unit = rateUnit;
    st.preview_cache_precision = precision;
}

void FactoryNodeEditor::pumpGeneratorAsync() {
    if (!m_generator) return;
    auto& st = *m_generator;

    // 1. Reap finished cancelled jobs without blocking
    for (auto it = st.cancelling_jobs.begin(); it != st.cancelling_jobs.end();) {
        bool isDone = true;
        if (*it && (*it)->shared) {
            std::lock_guard<std::mutex> lock((*it)->shared->mutex);
            isDone = (*it)->shared->done;
        }
        if (isDone) {
            if (*it && (*it)->worker.joinable()) {
                (*it)->worker.join();
            }
            it = st.cancelling_jobs.erase(it);
        } else {
            ++it;
        }
    }

    // 2. Check active job completion
    if (!st.active_job || !st.active_job->shared) return;
    bool done = false;
    {
        std::lock_guard<std::mutex> lock(st.active_job->shared->mutex);
        done = st.active_job->shared->done;
    }
    if (!done) return;

    auto job = std::move(st.active_job);
    if (job->worker.joinable()) {
        job->worker.join();
    }

    GeneratorResult res;
    bool cancelled = false;
    std::shared_ptr<const CatalogIncidenceIndex> builtIndex;
    const GameData* indexPkgPtr = nullptr;
    uint64_t indexGlobalsRev = 0;
    uint64_t solvedGlobalsRev = 0;
    {
        std::lock_guard<std::mutex> lock(job->shared->mutex);
        cancelled = job->shared->cancelled;
        res = std::move(job->shared->result);
        builtIndex = std::move(job->shared->built_index);
        indexPkgPtr = job->shared->index_pkg_ptr;
        indexGlobalsRev = job->shared->index_globals_rev;
        solvedGlobalsRev = job->shared->solved_globals_rev;
    }

    if (builtIndex && m_graph &&
        indexPkgPtr == m_graph->getGameDataShared().get() &&
        indexGlobalsRev == m_graph->getGlobalsRevision()) {
        st.cached_index = std::move(builtIndex);
        st.cached_index_pkg_ptr = indexPkgPtr;
        st.cached_index_globals_rev = indexGlobalsRev;
        ++st.cached_index_gen;
    }

    if (!cancelled && res.status != GeneratorStatus::Cancelled && !st.pending_regen && m_graph) {
        st.applyResult(std::move(res), solvedGlobalsRev);
    }

    // 3. If another regeneration was queued while the previous job was in flight, launch one
    //    fresh coalesced job now so rapid clicks never stack concurrent SCIP worker threads.
    if (st.pending_regen && !st.active_job && m_graph) {
        st.pending_regen = false;
        if (hasValidGeneratorTargetsAndAnchors(st.req)) {
            triggerGeneratorRegenerate(/*synchronous=*/false);
        }
    }
}

void FactoryNodeEditor::waitForGenerator() {
    if (!m_generator) return;
    auto& st = *m_generator;
    while (true) {
        if (!st.active_job && st.pending_regen) {
            pumpGeneratorAsync();
        }
        std::shared_ptr<GeneratorPanelState::AsyncShared> nextShared;
        if (st.active_job && st.active_job->shared) {
            nextShared = st.active_job->shared;
        } else {
            for (const auto& j : st.cancelling_jobs) {
                if (j && j->shared) {
                    nextShared = j->shared;
                    break;
                }
            }
        }
        if (!nextShared) break;
        {
            std::unique_lock<std::mutex> lock(nextShared->mutex);
            nextShared->cv.wait(lock, [&]() { return nextShared->done; });
        }
        pumpGeneratorAsync();
    }
    pumpGeneratorAsync();
}

void FactoryNodeEditor::cancelGenerator() {
    if (!m_generator) return;
    m_generator->pending_regen = false;
    if (!m_generator->active_job) return;
    auto job = std::move(m_generator->active_job);
    if (job->cancel_flag) {
        job->cancel_flag->store(true, std::memory_order_relaxed);
    }
    m_generator->cancelling_jobs.push_back(std::move(job));
}

bool FactoryNodeEditor::isGeneratorBusy() const {
    return m_generator && (m_generator->active_job != nullptr || m_generator->pending_regen);
}

bool FactoryNodeEditor::isGeneratorStampActive() const {
    return m_generator && m_generator->stamp_active;
}

void FactoryNodeEditor::cancelGeneratorStamp() {
    if (m_generator) {
        m_generator->clearStamp();
    }
}

bool FactoryNodeEditor::startGeneratorStamp(bool wrapAsSubgraph) {
    if (!m_graph || !m_generator) return false;
    auto& st = *m_generator;
    if (!st.last_result || st.last_result->status != GeneratorStatus::Success ||
        !st.last_result->preview_graph || st.last_result->preview_graph->getNodes().empty()) {
        return false;
    }

    const AppSettings& settings = SettingsManager::instance().getSettings();
    const NodeDensity density = settings.nodeDensity;
    const LinkStyle linkStyle = settings.linkStyle;
    st.rebuildPreviewRenderCacheIfNeeded(density, linkStyle);

    st.clearStamp();
    st.stamp_active = true;
    st.stamp_wrap_as_subgraph = wrapAsSubgraph;

    const FactoryGraph& pGraph = *st.last_result->preview_graph;
    const Vec2 originMin = st.preview_has_bounds ? st.preview_node_bounds.min : Vec2{0.0f, 0.0f};

    if (wrapAsSubgraph) {
        std::vector<uint64_t> allNodeIds;
        allNodeIds.reserve(pGraph.getNodes().size());
        for (const Node& n : pGraph.getNodes()) {
            allNodeIds.push_back(n.id);
        }
        st.stamp_subgraph_name = proposeSubgraphName(pGraph, kRootSubgraphId, allNodeIds);
        if (st.stamp_subgraph_name.empty()) {
            st.stamp_subgraph_name = "Generated Line";
        }

        // Estimate SubgraphCard layout dimensions accurately for ghost silhouette
        SubgraphCardView ghostCard;
        std::unordered_set<std::string> seenIn, seenOut;
        for (const Node& n : pGraph.getNodes()) {
            if (n.kind == NodeKind::ResourceSource && !n.local_only &&
                !n.virtual_resource_key.empty() && seenIn.insert(n.virtual_resource_key).second) {
                ProxyPinView pv;
                pv.resource_key = n.virtual_resource_key;
                pv.is_output = false;
                pv.has_stub_terminals = true;
                ghostCard.input_pins.push_back(std::move(pv));
                st.stamp_sg_in_resources.push_back(n.virtual_resource_key);
            } else if (n.kind == NodeKind::ResourceSink && !n.local_only &&
                       !n.virtual_resource_key.empty() && seenOut.insert(n.virtual_resource_key).second) {
                ProxyPinView pv;
                pv.resource_key = n.virtual_resource_key;
                pv.is_output = true;
                pv.has_stub_terminals = true;
                ghostCard.output_pins.push_back(std::move(pv));
                st.stamp_sg_out_resources.push_back(n.virtual_resource_key);
            }
        }
        const NodeLayout cardLayout = computeSubgraphCardLayout(ghostCard, density);
        st.stamp_ghost_size = cardLayout.size;
    } else {
        st.stamp_ghost_size = st.preview_has_bounds
            ? Vec2{st.preview_node_bounds.width(), st.preview_node_bounds.height()}
            : Vec2{200.0f, 120.0f};
        st.stamp_flat_node_rects.reserve(st.preview_nodes.size());
        for (const auto& pn : st.preview_nodes) {
            const Node* n = pGraph.getNode(pn.node_id);
            if (!n) continue;
            const Vec2 pos = (n->position.isFinite() ? n->position : Vec2{0.0f, 0.0f}) - originMin;
            st.stamp_flat_node_rects.push_back(Rect{pos, pos + pn.layout.size});
        }
        st.stamp_flat_wire_polylines.reserve(st.preview_wires.size());
        for (const auto& pw : st.preview_wires) {
            if (pw.path.polyline.size() < 2) continue;
            std::vector<Vec2> shifted;
            shifted.reserve(pw.path.polyline.size());
            for (const Vec2& pt : pw.path.polyline) {
                shifted.push_back(pt - originMin);
            }
            st.stamp_flat_wire_polylines.push_back(std::move(shifted));
        }
    }

    return true;
}

bool FactoryNodeEditor::placeGeneratedPreview(
    std::optional<Vec2> anchorOverride,
    std::optional<bool> wrapOverride) {
    if (!m_graph || !m_generator) return false;
    auto& st = *m_generator;
    if (!st.last_result || st.last_result->status != GeneratorStatus::Success ||
        !st.last_result->preview_graph || st.last_result->preview_graph->getNodes().empty()) {
        return false;
    }

    commitPendingEdits();
    const bool wrap = wrapOverride.value_or(st.wrap_as_subgraph);
    const NodeDensity density = SettingsManager::instance().getSettings().nodeDensity;

    // If no explicit anchor was provided and the current canvas is completely empty,
    // place cleanly at the current viewport center (or (0, 0) if not rendered yet).
    std::optional<Vec2> resolvedAnchor = anchorOverride;
    if (!resolvedAnchor.has_value()) {
        ensureCanvasViewFresh();
        const bool canvasEmpty =
            m_cachedCanvasView.direct_node_ids.empty() &&
            m_cachedCanvasView.subgraph_cards.empty() &&
            m_cachedCanvasView.portals.empty();
        if (canvasEmpty && m_context && m_hasRenderedOnce && !m_inEditorBeginEnd) {
            ed::EditorContext* prevCtx = ed::GetCurrentEditor();
            ed::SetCurrentEditor(m_context);
            ImVec2 scroll(0.0f, 0.0f);
            float zoom = 1.0f;
            ed::GetViewState(&scroll, &zoom);
            if (!std::isfinite(zoom) || zoom <= 1e-4f) zoom = 1.0f;
            const ImVec2 sz = (m_windowSize.x > 4.0f && m_windowSize.y > 4.0f) ? m_windowSize : ImVec2(800.0f, 600.0f);
            const Vec2 viewCenter{(scroll.x + sz.x * 0.5f) / zoom, (scroll.y + sz.y * 0.5f) / zoom};
            const Vec2 halfBounds = wrap
                ? Vec2{90.0f, 48.0f}
                : Vec2{st.last_result->preview_bounding_box.width() * 0.5f,
                       st.last_result->preview_bounding_box.height() * 0.5f};
            Vec2 pt = viewCenter - halfBounds;
            const AppSettings& settings = SettingsManager::instance().getSettings();
            if (settings.snapToGrid) {
                pt = grid_snap::snapPointToGrid(pt, grid_snap::clampGridSnapSize(settings.gridSnapSize));
            }
            resolvedAnchor = pt;
            ed::SetCurrentEditor(prevCtx);
        }
    }

    auto cmd = std::make_unique<PlaceGeneratedGraphCommand>(
        *st.last_result->preview_graph,
        m_activeSubgraphId,
        wrap,
        resolvedAnchor,
        std::string{},
        density);
    const PlaceGeneratedGraphCommand* cmdPtr = cmd.get();
    executeCommand(std::move(cmd));

    const uint64_t createdSgId = cmdPtr ? cmdPtr->getCreatedSubgraphId() : kRootSubgraphId;
    const std::vector<uint64_t> createdTopNodes = cmdPtr ? cmdPtr->getCreatedTopLevelNodeIds() : std::vector<uint64_t>{};

    if (wrap && createdSgId != kRootSubgraphId) {
        selectCanvasItems({}, {createdSgId}, /*append=*/false);
        if (!anchorOverride.has_value()) {
            focusSubgraph(createdSgId, /*zoomToFit=*/true);
        }
        const Subgraph* sg = m_graph->getSubgraph(createdSgId);
        NotificationManager::instance().addToast(
            "Generated Subgraph Placed",
            "Placed '" + (sg ? sg->name : std::string("Generated Line")) + "'",
            NotificationType::Success,
            3.0f);
        return true;
    }
    if (!wrap && !createdTopNodes.empty()) {
        selectCanvasItems(createdTopNodes, {}, /*append=*/false);
        if (!anchorOverride.has_value()) {
            fitSelection();
        }
        NotificationManager::instance().addToast(
            "Generated Line Placed",
            "Placed " + std::to_string(createdTopNodes.size()) + " nodes onto canvas",
            NotificationType::Success,
            3.0f);
        return true;
    }
    return false;
}

GeneratorRequest& FactoryNodeEditor::generatorRequest() {
    return ensureGeneratorState().req;
}

const GeneratorRequest& FactoryNodeEditor::generatorRequest() const {
    static const GeneratorRequest kEmptyReq;
    return m_generator ? m_generator->req : kEmptyReq;
}

const GeneratorResult* FactoryNodeEditor::generatorLastResult() const {
    if (!m_generator || !m_generator->last_result.has_value()) return nullptr;
    return &(*m_generator->last_result);
}

void FactoryNodeEditor::triggerGeneratorRegenerate(bool synchronous) {
    if (!m_graph) return;
    auto& st = ensureGeneratorState();
    st.ensurePackMetaFresh(*m_graph);
    st.clearStamp();

    if (!hasValidGeneratorTargetsAndAnchors(st.req)) {
        cancelGenerator();
        st.last_result.reset();
        st.preview_totals_valid = false;
        st.invalidatePreviewCache();
        return;
    }

    // In async mode, coalesce rapid consecutive triggers into a single pending job rather than
    // spawning overlapping SCIP worker threads in cancelling_jobs.
    if (!synchronous && st.async_enabled && st.active_job) {
        if (st.active_job->cancel_flag) {
            st.active_job->cancel_flag->store(true, std::memory_order_relaxed);
        }
        st.pending_regen = true;
        return;
    }

    cancelGenerator();

    // Build request snapshot with current display & layout settings
    GeneratorRequest reqCopy = st.req;
    const AppSettings& settings = SettingsManager::instance().getSettings();
    reqCopy.layout_options.density = settings.nodeDensity;
    reqCopy.layout_options.link_style = settings.linkStyle;
    reqCopy.layout_options.snap_to_grid = settings.snapToGrid;
    reqCopy.layout_options.grid_snap_size = settings.gridSnapSize;
    applyAutoLayoutSpacingPreset(reqCopy.layout_options, settings.autoLayoutSpacing);
    reqCopy.layout_options.preserve_centroid = false;
    reqCopy.display_rate_unit = m_graph->getRateUnit();
    reqCopy.display_precision = m_graph->getDisplayPrecision();

    std::shared_ptr<const GameData> pkg = m_graph->getGameDataShared();
    const gamedata::ResolvedGlobals globals = m_graph->getResolvedGlobals();
    const uint64_t globalsRev = m_graph->getGlobalsRevision();
    const std::unordered_map<std::string, gamedata::ParamValue> storedGlobals = m_graph->getGlobals();
    const std::vector<std::string> preferredMachines = m_graph->getPreferredMachines();

    std::shared_ptr<const CatalogIncidenceIndex> cachedIndex;
    if (st.cached_index &&
        st.cached_index_pkg_ptr == pkg.get() &&
        st.cached_index_globals_rev == globalsRev) {
        cachedIndex = st.cached_index;
    }

    if (synchronous || !st.async_enabled) {
        if (!cachedIndex) {
            auto idx = std::make_shared<CatalogIncidenceIndex>(
                CatalogIncidenceIndex::build(*pkg, globals, globalsRev, nullptr));
            st.cached_index = idx;
            st.cached_index_pkg_ptr = pkg.get();
            st.cached_index_globals_rev = globalsRev;
            ++st.cached_index_gen;
            cachedIndex = std::move(idx);
        }
        GeneratorResult res = ProductionGenerator::generate(
            pkg, reqCopy, *cachedIndex, globals, preferredMachines, &storedGlobals, nullptr);
        st.applyResult(std::move(res), globalsRev);
        return;
    }

    auto job = std::make_unique<GeneratorPanelState::AsyncJob>();
    job->id = st.next_job_id++;
    job->globals_rev = globalsRev;
    job->cancel_flag = std::make_shared<std::atomic<bool>>(false);
    job->shared = std::make_shared<GeneratorPanelState::AsyncShared>();

    auto cancelFlag = job->cancel_flag;
    auto shared = job->shared;

    job->worker = std::thread([pkg = std::move(pkg),
                               reqCopy = std::move(reqCopy),
                               globals = std::move(globals),
                               globalsRev,
                               storedGlobals = std::move(storedGlobals),
                               preferredMachines = std::move(preferredMachines),
                               cachedIndex = std::move(cachedIndex),
                               cancelFlag = std::move(cancelFlag),
                               shared = std::move(shared)]() mutable {
        std::shared_ptr<const CatalogIncidenceIndex> localIndex = std::move(cachedIndex);
        std::shared_ptr<const CatalogIncidenceIndex> newlyBuiltIndex;
        if (!localIndex) {
            auto idx = std::make_shared<CatalogIncidenceIndex>(
                CatalogIncidenceIndex::build(*pkg, globals, globalsRev, cancelFlag.get()));
            if (idx->cancelled() || cancelFlag->load(std::memory_order_relaxed)) {
                {
                    std::lock_guard<std::mutex> lock(shared->mutex);
                    shared->cancelled = true;
                    shared->done = true;
                }
                shared->cv.notify_all();
                return;
            }
            localIndex = idx;
            newlyBuiltIndex = std::move(idx);
        }

        GeneratorResult res = ProductionGenerator::generate(
            pkg, reqCopy, *localIndex, globals, preferredMachines, &storedGlobals, cancelFlag.get());
        const bool wasCancelled =
            cancelFlag->load(std::memory_order_relaxed) || res.status == GeneratorStatus::Cancelled;

        {
            std::lock_guard<std::mutex> lock(shared->mutex);
            shared->cancelled = wasCancelled;
            if (!wasCancelled) {
                shared->result = std::move(res);
                shared->solved_globals_rev = globalsRev;
            }
            if (newlyBuiltIndex) {
                shared->built_index = std::move(newlyBuiltIndex);
                shared->index_pkg_ptr = pkg.get();
                shared->index_globals_rev = globalsRev;
            }
            shared->done = true;
        }
        shared->cv.notify_all();
    });

    st.active_job = std::move(job);
}

bool FactoryNodeEditor::blacklistFromGenerator(
    GeneratorBlacklistKind kind,
    const std::string& id,
    const std::string& displayName) {
    if (!m_graph) return false;
    auto& st = ensureGeneratorState();
    const auto& pkg = m_graph->getGameData();

    // Copy by value up front because mutating st.req.inputs / st.req.blacklist below can
    // reallocate containers that a caller's const std::string& argument may alias.
    const std::string idCopy = id;
    std::string label = displayName;
    if (label.empty()) {
        if (kind == GeneratorBlacklistKind::Recipe) {
            if (const Recipe* r = pkg.findRecipe(idCopy)) label = r->name.empty() ? r->id : r->name;
        } else if (kind == GeneratorBlacklistKind::Machine) {
            if (const Machine* m = pkg.findMachine(idCopy)) label = m->name.empty() ? m->id : m->name;
        } else if (kind == GeneratorBlacklistKind::ResourceInput) {
            label = getResourceDisplayName(pkg, idCopy);
        }
        if (label.empty()) label = idCopy;
    }

    const bool wasInInputs = std::any_of(
        st.req.inputs.begin(), st.req.inputs.end(),
        [&](const GeneratorInputSpec& inp) { return inp.resource_id == idCopy; });

    if (!addBlacklistEntry(st.req, kind, idCopy, label)) {
        return false;
    }

    if (kind == GeneratorBlacklistKind::ResourceInput && !wasInInputs) {
        const bool isNatRaw = st.cached_index && st.cached_index->isNaturalRaw(idCopy);
        for (auto& inp : st.req.inputs) {
            if (inp.resource_id == idCopy) {
                inp.auto_added_raw = isNatRaw;
                break;
            }
        }
    }

    st.undo_banner.visible = true;
    st.undo_banner.entry = GeneratorBlacklistEntry{kind, idCopy, label, st.req.next_blacklist_seq - 1};
    if (kind == GeneratorBlacklistKind::Recipe) {
        st.undo_banner.message = "Blacklisted recipe '" + label + "'";
    } else if (kind == GeneratorBlacklistKind::Machine) {
        st.undo_banner.message = "Disabled machine '" + label + "'";
    } else {
        st.undo_banner.message = "Disabled input '" + label + "' (0)";
    }

    if (st.auto_regenerate && hasValidGeneratorTargetsAndAnchors(st.req)) {
        if (st.in_panel_draw) {
            st.pending_draw_regen = true;
        } else {
            triggerGeneratorRegenerate(/*synchronous=*/false);
        }
    }
    return true;
}

bool FactoryNodeEditor::restoreFromGeneratorBlacklist(
    GeneratorBlacklistKind kind,
    const std::string& id) {
    auto& st = ensureGeneratorState();
    const std::string idCopy = id;
    auto pruneRedundantAutoRawInputs = [&]() {
        if (!st.req.auto_raw_inputs) return;
        st.req.inputs.erase(
            std::remove_if(st.req.inputs.begin(), st.req.inputs.end(),
                           [&](const GeneratorInputSpec& inp) {
                               const bool isNatRaw = st.cached_index
                                   ? st.cached_index->isNaturalRaw(inp.resource_id)
                                   : inp.auto_added_raw;
                               return isNatRaw && inp.auto_added_raw && inp.enabled &&
                                      inp.unlimited && !inp.custom_cost_weight.has_value();
                           }),
            st.req.inputs.end());
    };

    if (!removeBlacklistEntry(st.req, kind, idCopy)) {
        return false;
    }
    pruneRedundantAutoRawInputs();
    if (st.undo_banner.visible && st.undo_banner.entry.kind == kind && st.undo_banner.entry.id == idCopy) {
        st.undo_banner.visible = false;
    }
    if (st.auto_regenerate && hasValidGeneratorTargetsAndAnchors(st.req)) {
        if (st.in_panel_draw) {
            st.pending_draw_regen = true;
        } else {
            triggerGeneratorRegenerate(/*synchronous=*/false);
        }
    }
    return true;
}

bool FactoryNodeEditor::undoLastGeneratorBlacklist() {
    auto& st = ensureGeneratorState();
    auto removed = undoLastBlacklistEntry(st.req);
    if (!removed.has_value()) {
        return false;
    }
    if (st.req.auto_raw_inputs && removed->kind == GeneratorBlacklistKind::ResourceInput) {
        st.req.inputs.erase(
            std::remove_if(st.req.inputs.begin(), st.req.inputs.end(),
                           [&](const GeneratorInputSpec& inp) {
                               const bool isNatRaw = st.cached_index
                                   ? st.cached_index->isNaturalRaw(inp.resource_id)
                                   : inp.auto_added_raw;
                               return inp.resource_id == removed->id && isNatRaw &&
                                      inp.auto_added_raw && inp.enabled && inp.unlimited &&
                                      !inp.custom_cost_weight.has_value();
                           }),
            st.req.inputs.end());
    }
    if (st.undo_banner.visible &&
        st.undo_banner.entry.kind == removed->kind &&
        st.undo_banner.entry.id == removed->id) {
        st.undo_banner.visible = false;
    }
    if (st.auto_regenerate && hasValidGeneratorTargetsAndAnchors(st.req)) {
        if (st.in_panel_draw) {
            st.pending_draw_regen = true;
        } else {
            triggerGeneratorRegenerate(/*synchronous=*/false);
        }
    }
    return true;
}

void FactoryNodeEditor::clearGeneratorBlacklist() {
    auto& st = ensureGeneratorState();
    const bool hadAny = !st.req.blacklist.empty();
    clearBlacklist(st.req);
    if (st.req.auto_raw_inputs) {
        st.req.inputs.erase(
            std::remove_if(st.req.inputs.begin(), st.req.inputs.end(),
                           [&](const GeneratorInputSpec& inp) {
                               const bool isNatRaw = st.cached_index
                                   ? st.cached_index->isNaturalRaw(inp.resource_id)
                                   : inp.auto_added_raw;
                               return isNatRaw && inp.auto_added_raw && inp.enabled &&
                                      inp.unlimited && !inp.custom_cost_weight.has_value();
                           }),
            st.req.inputs.end());
    }
    st.undo_banner.visible = false;
    if (hadAny && st.auto_regenerate && hasValidGeneratorTargetsAndAnchors(st.req)) {
        if (st.in_panel_draw) {
            st.pending_draw_regen = true;
        } else {
            triggerGeneratorRegenerate(/*synchronous=*/false);
        }
    }
}

std::vector<std::string> FactoryNodeEditor::getCurrentGeneratorBlacklistedMachines() const {
    std::vector<std::string> out;
    if (!m_generator) return out;
    for (const auto& entry : m_generator->req.blacklist) {
        if (entry.kind == GeneratorBlacklistKind::Machine && !entry.id.empty()) {
            out.push_back(entry.id);
        }
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

bool FactoryNodeEditor::saveGeneratorMachineBlacklistPreset(const std::string& presetName, bool persist) {
    if (!m_graph) return false;
    const std::string& gameId = m_graph->getGameData().game.id;
    if (gameId.empty()) return false;
    const std::vector<std::string> machines = getCurrentGeneratorBlacklistedMachines();
    if (machines.empty()) return false;
    return SettingsManager::instance().saveGeneratorBlacklistPreset(gameId, presetName, machines, persist);
}

bool FactoryNodeEditor::applyGeneratorMachineBlacklistPreset(const std::string& presetName, bool merge) {
    if (!m_graph) return false;
    const auto& pkg = m_graph->getGameData();
    const std::string& gameId = pkg.game.id;
    if (gameId.empty()) return false;

    const auto& presets = SettingsManager::instance().getGeneratorBlacklistPresets(gameId);
    const std::string targetLower = toLowerAsciiLocal(presetName);
    const GeneratorBlacklistPreset* found = nullptr;
    for (const auto& p : presets) {
        if (toLowerAsciiLocal(p.name) == targetLower) {
            found = &p;
            break;
        }
    }
    if (!found) return false;

    auto& st = ensureGeneratorState();
    bool changed = false;

    if (!merge) {
        const size_t oldSize = st.req.blacklist.size();
        st.req.blacklist.erase(
            std::remove_if(st.req.blacklist.begin(), st.req.blacklist.end(),
                           [](const GeneratorBlacklistEntry& e) {
                               return e.kind == GeneratorBlacklistKind::Machine;
                           }),
            st.req.blacklist.end());
        if (st.req.blacklist.size() != oldSize) {
            changed = true;
        }
        if (st.undo_banner.visible && st.undo_banner.entry.kind == GeneratorBlacklistKind::Machine) {
            st.undo_banner.visible = false;
        }
    }

    size_t appliedCount = 0;
    for (const std::string& rawMid : found->machine_ids) {
        const std::string resolvedMid = pkg.resolveMachineId(rawMid);
        const Machine* mach = pkg.findMachine(resolvedMid);
        if (!mach) continue;
        const std::string label = mach->name.empty() ? mach->id : mach->name;
        if (addBlacklistEntry(st.req, GeneratorBlacklistKind::Machine, resolvedMid, label)) {
            changed = true;
            ++appliedCount;
        }
    }

    if (changed && st.auto_regenerate && hasValidGeneratorTargetsAndAnchors(st.req)) {
        if (st.in_panel_draw) {
            st.pending_draw_regen = true;
        } else {
            triggerGeneratorRegenerate(/*synchronous=*/false);
        }
    }
    return true;
}

bool FactoryNodeEditor::deleteGeneratorMachineBlacklistPreset(const std::string& presetName, bool persist) {
    if (!m_graph) return false;
    const std::string& gameId = m_graph->getGameData().game.id;
    if (gameId.empty()) return false;
    return SettingsManager::instance().deleteGeneratorBlacklistPreset(gameId, presetName, persist);
}

bool FactoryNodeEditor::clearGeneratorMachineBlacklist() {
    auto& st = ensureGeneratorState();
    const size_t oldSize = st.req.blacklist.size();
    st.req.blacklist.erase(
        std::remove_if(st.req.blacklist.begin(), st.req.blacklist.end(),
                       [](const GeneratorBlacklistEntry& e) {
                           return e.kind == GeneratorBlacklistKind::Machine;
                       }),
        st.req.blacklist.end());
    if (st.req.blacklist.size() == oldSize) {
        return false;
    }
    if (st.undo_banner.visible && st.undo_banner.entry.kind == GeneratorBlacklistKind::Machine) {
        st.undo_banner.visible = false;
    }
    if (st.auto_regenerate && hasValidGeneratorTargetsAndAnchors(st.req)) {
        if (st.in_panel_draw) {
            st.pending_draw_regen = true;
        } else {
            triggerGeneratorRegenerate(/*synchronous=*/false);
        }
    }
    return true;
}

bool FactoryNodeEditor::applyGeneratorFix(const GeneratorFixAction& fix) {
    if (!m_graph) return false;
    auto& st = ensureGeneratorState();
    if (!applyGeneratorFixAction(st.req, fix, m_graph->getGameData())) {
        return false;
    }
    if (st.req.auto_raw_inputs && fix.kind == GeneratorFixKind::EnableInputResource) {
        st.req.inputs.erase(
            std::remove_if(st.req.inputs.begin(), st.req.inputs.end(),
                           [&](const GeneratorInputSpec& inp) {
                               const bool isNatRaw = st.cached_index
                                   ? st.cached_index->isNaturalRaw(inp.resource_id)
                                   : inp.auto_added_raw;
                               return inp.resource_id == fix.target_id && isNatRaw &&
                                      inp.enabled && inp.unlimited && !inp.custom_cost_weight.has_value();
                           }),
            st.req.inputs.end());
    }
    if (st.undo_banner.visible) {
        if ((fix.kind == GeneratorFixKind::ReenableRecipe &&
             st.undo_banner.entry.kind == GeneratorBlacklistKind::Recipe &&
             st.undo_banner.entry.id == fix.target_id) ||
            (fix.kind == GeneratorFixKind::ReenableMachine &&
             st.undo_banner.entry.kind == GeneratorBlacklistKind::Machine &&
             st.undo_banner.entry.id == fix.target_id) ||
            (fix.kind == GeneratorFixKind::EnableInputResource &&
             st.undo_banner.entry.kind == GeneratorBlacklistKind::ResourceInput &&
             st.undo_banner.entry.id == fix.target_id)) {
            st.undo_banner.visible = false;
        }
    }
    if (fix.kind == GeneratorFixKind::ClearPickerFilters) {
        st.range_filter_bufs.clear();
    }
    if (st.in_panel_draw) {
        st.pending_draw_regen = true;
    } else {
        triggerGeneratorRegenerate(/*synchronous=*/false);
    }
    return true;
}

bool FactoryNodeEditor::isGeneratorUndoBannerVisible() const {
    return m_generator && m_generator->undo_banner.visible;
}

bool FactoryNodeEditor::clickGeneratorUndoBanner() {
    if (!m_generator || !m_generator->undo_banner.visible) return false;
    const auto entry = m_generator->undo_banner.entry;
    m_generator->undo_banner.visible = false;
    return restoreFromGeneratorBlacklist(entry.kind, entry.id);
}

bool FactoryNodeEditor::isGeneratorWrapAsSubgraph() const {
    return m_generator ? m_generator->wrap_as_subgraph : true;
}

void FactoryNodeEditor::setGeneratorWrapAsSubgraph(bool wrap) {
    ensureGeneratorState().wrap_as_subgraph = wrap;
}

bool FactoryNodeEditor::isGeneratorStampWithCursor() const {
    return m_generator ? m_generator->stamp_with_cursor : false;
}

void FactoryNodeEditor::setGeneratorStampWithCursor(bool stamp) {
    ensureGeneratorState().stamp_with_cursor = stamp;
}

bool FactoryNodeEditor::isGeneratorAutoRegenerate() const {
    return m_generator ? m_generator->auto_regenerate : true;
}

void FactoryNodeEditor::setGeneratorAutoRegenerate(bool autoRegen) {
    ensureGeneratorState().auto_regenerate = autoRegen;
}

void FactoryNodeEditor::setGeneratorAsyncEnabled(bool enabled) {
    ensureGeneratorState().async_enabled = enabled;
}

bool FactoryNodeEditor::isGeneratorAsyncEnabled() const {
    return m_generator ? m_generator->async_enabled : true;
}

// ============================================================================
// Stamp with Cursor Ghost Overlay on Main Canvas (G6)
// ============================================================================

void FactoryNodeEditor::drawAndHandleGeneratorStampOverlay() {
    if (!m_generator || !m_generator->stamp_active || !m_graph) return;
    auto& st = *m_generator;
    if (!st.last_result || st.last_result->status != GeneratorStatus::Success ||
        !st.last_result->preview_graph) {
        st.clearStamp();
        return;
    }

    const theme::ThemePalette& pal = theme::getActiveThemePalette();
    const AppSettings& settings = SettingsManager::instance().getSettings();
    const ImGuiIO& io = ImGui::GetIO();

    const bool anyPopupOpen = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId);
    const ImVec2 mouseScreen = ImGui::GetMousePos();
    const bool mouseInCanvasRect =
        mouseScreen.x >= m_windowPos.x && mouseScreen.x <= m_windowPos.x + m_windowSize.x &&
        mouseScreen.y >= m_windowPos.y && mouseScreen.y <= m_windowPos.y + m_windowSize.y;
    const bool canvasHovered = !anyPopupOpen && mouseInCanvasRect &&
                               ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows |
                                                      ImGuiHoveredFlags_AllowWhenBlockedByActiveItem);

    // Handle Escape anywhere while active
    if (ImGui::IsKeyPressed(ImGuiKey_Escape, /*repeat=*/false)) {
        st.clearStamp();
        return;
    }

    // Compute cursor canvas anchor (centered on cursor, snapped to grid when enabled)
    ImVec2 cursorCanvas = ed::ScreenToCanvas(mouseScreen);
    Vec2 anchor{
        cursorCanvas.x - st.stamp_ghost_size.x * 0.5f,
        cursorCanvas.y - st.stamp_ghost_size.y * 0.5f
    };
    const bool snapNow = grid_snap::shouldSnapToGrid(
        settings.snapToGrid, settings.snapModifierMode, io.KeyAlt);
    if (snapNow) {
        anchor = grid_snap::snapPointToGrid(anchor, grid_snap::clampGridSnapSize(settings.gridSnapSize));
    }

    // Draw translucent ghost in canvas coordinates on CanvasOverlay channel
    if (canvasHovered) {
        if (ImDrawList* dl = ed::GetCanvasOverlayDrawList()) {
            const ImU32 fillCol = toU32Alpha(pal.accent, 0.14f);
            const ImU32 borderCol = toU32Alpha(pal.accent, 0.85f);
            const ImU32 wireCol = toU32Alpha(pal.accent, 0.65f);
            ImFont* uiFont = FontRegistry::resolveUiFont();
            if (!uiFont) uiFont = ImGui::GetFont();

            if (st.stamp_wrap_as_subgraph) {
                const ImVec2 rMin(anchor.x, anchor.y);
                const ImVec2 rMax(anchor.x + st.stamp_ghost_size.x, anchor.y + st.stamp_ghost_size.y);
                dl->AddRectFilled(rMin, rMax, toU32Alpha(pal.subgraphBg, 0.72f), 5.0f);
                dl->AddRectFilled(rMin, ImVec2(rMax.x, rMin.y + NodeLayoutMetrics::kHeaderHeight),
                                  toU32Alpha(pal.subgraphHeaderBg, 0.80f), 5.0f, ImDrawFlags_RoundCornersTop);
                ui_icons::drawDashedRoundedRect(dl, rMin, rMax, borderCol, 5.0f, 1.8f, 6.0f, 4.0f);

                const std::string title = truncateForFontSize(
                    uiFont, 13.0f, st.stamp_subgraph_name, std::max(40.0f, st.stamp_ghost_size.x - 16.0f));
                dl->AddText(uiFont, 13.0f, ImVec2(rMin.x + 8.0f, rMin.y + 3.0f),
                            toU32Alpha(pal.textPrimary, 0.90f), title.c_str());

                const auto& pkg = m_graph->getGameData();
                auto drawGhostPins = [&](const std::vector<std::string>& resIds, bool isInput) {
                    float py = rMin.y + NodeLayoutMetrics::kHeaderHeight + 12.0f;
                    const float px = isInput ? (rMin.x + 10.0f) : (rMax.x - 10.0f);
                    for (size_t i = 0; i < resIds.size() && py < rMax.y - 8.0f; ++i) {
                        dl->AddCircleFilled(ImVec2(isInput ? rMin.x : rMax.x, py), 4.0f, borderCol);
                        if (const Resource* res = pkg.findResource(resIds[i])) {
                            ImTextureID tex = IconCache::instance().getResourceIcon(m_iconPackageId, *res);
                            const float ix = isInput ? (px + 2.0f) : (px - 18.0f);
                            dl->AddImage(tex, ImVec2(ix, py - 8.0f), ImVec2(ix + 16.0f, py + 8.0f),
                                         ImVec2(0, 0), ImVec2(1, 1), IM_COL32(255, 255, 255, 200));
                        }
                        py += NodeLayoutMetrics::kPinRowHeight + NodeLayoutMetrics::kPinRowSpacing;
                    }
                };
                drawGhostPins(st.stamp_sg_in_resources, true);
                drawGhostPins(st.stamp_sg_out_resources, false);
            } else {
                const ImVec2 bMin(anchor.x - 6.0f, anchor.y - 6.0f);
                const ImVec2 bMax(anchor.x + st.stamp_ghost_size.x + 6.0f, anchor.y + st.stamp_ghost_size.y + 6.0f);
                ui_icons::drawDashedRoundedRect(dl, bMin, bMax, toU32Alpha(pal.accent, 0.50f), 6.0f, 1.4f, 6.0f, 4.0f);

                std::vector<ImVec2> pts;
                for (const auto& poly : st.stamp_flat_wire_polylines) {
                    pts.clear();
                    pts.reserve(poly.size());
                    for (const Vec2& p : poly) {
                        pts.emplace_back(anchor.x + p.x, anchor.y + p.y);
                    }
                    if (pts.size() >= 2) {
                        dl->AddPolyline(pts.data(), static_cast<int>(pts.size()), wireCol, 0, 1.6f);
                    }
                }
                for (const Rect& nr : st.stamp_flat_node_rects) {
                    const ImVec2 nMin(anchor.x + nr.min.x, anchor.y + nr.min.y);
                    const ImVec2 nMax(anchor.x + nr.max.x, anchor.y + nr.max.y);
                    dl->AddRectFilled(nMin, nMax, fillCol, 4.0f);
                    dl->AddRect(nMin, nMax, borderCol, 4.0f, 0, 1.4f);
                }
            }
        }

        // Right-click (without drag) cancels stamp mode cleanly
        if (ImGui::IsMouseReleased(ImGuiMouseButton_Right) &&
            !ImGui::IsMouseDragging(ImGuiMouseButton_Right, 4.0f)) {
            st.clearStamp();
            return;
        }
        // Left-click commits stamp at snapped anchor (Shift+Click keeps stamping)
        if (ImGui::IsMouseClicked(ImGuiMouseButton_Left) && !io.KeyAlt) {
            st.pending_stamp_commit.pending = true;
            st.pending_stamp_commit.anchor = anchor;
            st.pending_stamp_commit.wrap_as_subgraph = st.stamp_wrap_as_subgraph;
            st.pending_stamp_commit.keep_stamp_active = io.KeyShift;
        }
    }

    // Screen-space top-center HUD banner while Stamp mode is active
    ed::Suspend();
    if (ImDrawList* fgDl = ImGui::GetWindowDrawList()) {
        const char* hudText = st.stamp_wrap_as_subgraph
            ? "Stamp Subgraph: Left-Click canvas to place · Shift+Click for multiple · Esc / Right-Click to cancel"
            : "Stamp Line: Left-Click canvas to place · Shift+Click for multiple · Esc / Right-Click to cancel";
        const ImVec2 tSz = ImGui::CalcTextSize(hudText);
        const float padX = 12.0f;
        const float padY = 6.0f;
        const float pillW = tSz.x + padX * 2.0f;
        const float pillH = tSz.y + padY * 2.0f;
        const ImVec2 pMin(m_windowPos.x + (m_windowSize.x - pillW) * 0.5f, m_windowPos.y + 10.0f);
        const ImVec2 pMax(pMin.x + pillW, pMin.y + pillH);
        fgDl->AddRectFilled(pMin, pMax, toU32Alpha(pal.panelBg, 0.94f), 5.0f);
        fgDl->AddRect(pMin, pMax, toU32Alpha(pal.accent, 0.90f), 5.0f, 0, 1.4f);
        fgDl->AddText(ImVec2(pMin.x + padX, pMin.y + padY), toU32Alpha(pal.textPrimary), hudText);
    }
    ed::Resume();
}

void FactoryNodeEditor::flushPendingGeneratorStampCommit() {
    if (!m_generator || !m_generator->pending_stamp_commit.pending) return;
    const auto commit = m_generator->pending_stamp_commit;
    m_generator->pending_stamp_commit = GeneratorPanelState::PendingStampCommit{};

    placeGeneratedPreview(commit.anchor, commit.wrap_as_subgraph);
    if (!commit.keep_stamp_active) {
        cancelGeneratorStamp();
    }
}

// ============================================================================
// Production Generator Dockable Panel Renderer (G1-G10, §2.6)
// ============================================================================

gamedata::RecipePickerTristate FactoryNodeEditor::cycleGeneratorTristateFilter(
    gamedata::RecipePickerTristate current) {
    switch (current) {
        case gamedata::RecipePickerTristate::Any:
            return gamedata::RecipePickerTristate::No;
        case gamedata::RecipePickerTristate::No:
            return gamedata::RecipePickerTristate::Yes;
        case gamedata::RecipePickerTristate::Yes:
        default:
            return gamedata::RecipePickerTristate::Any;
    }
}

void FactoryNodeEditor::drawGeneratorPanel() {
    if (!m_graph) {
        ImGui::TextDisabled("No active project.");
        return;
    }

    auto& st = ensureGeneratorState();
    pumpGeneratorAsync();
    st.ensurePackMetaFresh(*m_graph);
    st.in_panel_draw = true;
    st.pending_draw_regen = false;

    const auto& pkg = m_graph->getGameData();
    const theme::ThemePalette& pal = theme::getActiveThemePalette();
    const AppSettings& settings = SettingsManager::instance().getSettings();
    const float fontSize = ImGui::GetFontSize();
    const float frameH = ImGui::GetFrameHeight();
    const float iconSm = std::max(14.0f, fontSize * 0.95f);
    ImFont* mathFont = FontRegistry::resolveMathFont();
    ImFont* uiFont = ImGui::GetFont();

    // Auto-regenerate if project globals changed underneath an active preview or in-flight job
    const uint64_t curGlobalsRev = m_graph->getGlobalsRevision();
    const bool activeJobStaleGlobals =
        st.active_job && st.active_job->globals_rev != curGlobalsRev;
    const bool previewStaleGlobals =
        st.last_result.has_value() && !isGeneratorBusy() &&
        st.last_solved_globals_rev != curGlobalsRev;
    if ((activeJobStaleGlobals || previewStaleGlobals) &&
        st.auto_regenerate && hasValidGeneratorTargetsAndAnchors(st.req)) {
        triggerGeneratorRegenerate(/*synchronous=*/false);
    }

    bool requestMutated = false;

    auto markMutated = [&]() {
        requestMutated = true;
    };

    auto addOrUpdateTarget = [&](const std::string& resId) {
        for (const auto& t : st.req.targets) {
            if (t.resource_id == resId) return;
        }
        GeneratorTargetSpec spec;
        spec.resource_id = resId;
        spec.rate_unit = m_graph->getRateUnit();
        const double defaultDisplayRate = pkg.isResourceRateInvariant(resId) ? 10.0 : 10.0;
        spec.rate_expr = expr::formatNumberAsFormula(defaultDisplayRate);
        spec.canonical_rate_per_s = m_graph->fromResourceDisplayRateInUnit(resId, defaultDisplayRate, spec.rate_unit);
        st.req.targets.push_back(std::move(spec));
        markMutated();
    };

    auto addOrUpdateInput = [&](const std::string& resId,
                                bool enabled,
                                bool unlimited,
                                double canonicalCapPerSec,
                                const std::string& capExpr = {}) {
        const gamedata::RateUnit activeUnit = m_graph->getRateUnit();
        if (!enabled) {
            blacklistFromGenerator(GeneratorBlacklistKind::ResourceInput, resId, getResourceDisplayName(pkg, resId));
            return;
        }
        removeBlacklistEntry(st.req, GeneratorBlacklistKind::ResourceInput, resId);
        for (auto& inp : st.req.inputs) {
            if (inp.resource_id == resId) {
                inp.enabled = true;
                inp.unlimited = unlimited;
                inp.canonical_limit_per_s = unlimited ? 0.0 : std::max(0.0, canonicalCapPerSec);
                inp.limit_unit = activeUnit;
                inp.limit_expr = unlimited
                    ? std::string{}
                    : (!capExpr.empty()
                           ? capExpr
                           : expr::formatNumberAsFormula(m_graph->toResourceDisplayRate(resId, inp.canonical_limit_per_s)));
                markMutated();
                return;
            }
        }
        GeneratorInputSpec spec;
        spec.resource_id = resId;
        spec.enabled = true;
        spec.unlimited = unlimited;
        spec.canonical_limit_per_s = unlimited ? 0.0 : std::max(0.0, canonicalCapPerSec);
        spec.limit_unit = activeUnit;
        spec.limit_expr = unlimited
            ? std::string{}
            : (!capExpr.empty()
                   ? capExpr
                   : expr::formatNumberAsFormula(m_graph->toResourceDisplayRate(resId, spec.canonical_limit_per_s)));
        spec.auto_added_raw = st.cached_index && st.cached_index->isNaturalRaw(resId);
        st.req.inputs.push_back(std::move(spec));
        markMutated();
    };

    // ------------------------------------------------------------------------
    // Searchable 50k-ready Resource Picker Popup (shared by Targets & Inputs)
    // ------------------------------------------------------------------------
    auto drawResourcePickerPopup = [&]() {
        if (st.open_res_picker_popup) {
            ImGui::OpenPopup("##gen_resource_picker_popup");
            st.open_res_picker_popup = false;
        }
        constexpr float kPickerWidth = 360.0f;
        constexpr float kPickerListHeight = 300.0f;
        ImGui::SetNextWindowSizeConstraints(ImVec2(kPickerWidth, 120.0f), ImVec2(560.0f, 640.0f));
        if (!ImGui::BeginPopup("##gen_resource_picker_popup")) {
            return;
        }

        if (st.res_picker_focus_search) {
            ImGui::SetKeyboardFocusHere();
            st.res_picker_focus_search = false;
        }
        ImGui::SetNextItemWidth(kPickerWidth - 16.0f);
        ImGui::InputTextWithHint("##gen_res_search", "Search resources...", st.res_picker_search, sizeof(st.res_picker_search));

        if (!st.res_picker_for_target) {
            auto filterChip = [&](const char* lbl, int mode, bool first) {
                if (!first) ImGui::SameLine(0.0f, 4.0f);
                const bool active = (st.res_picker_filter_mode == mode);
                if (active) {
                    ImGui::PushStyleColor(ImGuiCol_Button, pal.accent);
                    ImGui::PushStyleColor(ImGuiCol_Text, ui_icons::contrastingTextColor(pal.accent));
                }
                if (ImGui::SmallButton(lbl)) {
                    st.res_picker_filter_mode = mode;
                    st.res_picker_highlight = 0;
                }
                if (active) ImGui::PopStyleColor(2);
            };
            filterChip("All##rpf_all", 0, true);
            if (st.cached_index) {
                filterChip("Natural Raw##rpf_raw", 1, false);
                filterChip("Intermediates##rpf_int", 2, false);
            }
        }

        const std::string queryLower = toLowerAsciiLocal(st.res_picker_search);
        const int effectiveFilter = st.res_picker_for_target ? 0 : st.res_picker_filter_mode;
        if (queryLower != st.last_res_query ||
            effectiveFilter != st.last_res_filter_mode ||
            st.last_res_index_gen != st.cached_index_gen) {
            st.filtered_res_indices.clear();
            st.filtered_res_indices.reserve(std::min<size_t>(st.all_resources.size(), 512));

            // Tokenize query by whitespace for fast AND matching across 50k+ resources
            std::vector<std::string_view> tokens;
            size_t pos = 0;
            while (pos < queryLower.size()) {
                while (pos < queryLower.size() && queryLower[pos] == ' ') ++pos;
                size_t start = pos;
                while (pos < queryLower.size() && queryLower[pos] != ' ') ++pos;
                if (pos > start) tokens.emplace_back(queryLower.data() + start, pos - start);
            }

            for (uint32_t i = 0; i < st.all_resources.size(); ++i) {
                const auto& e = st.all_resources[i];
                if (st.cached_index && effectiveFilter != 0) {
                    const bool isRaw = st.cached_index->isNaturalRaw(e.res_idx);
                    if (effectiveFilter == 1 && !isRaw) continue;
                    if (effectiveFilter == 2 && isRaw) continue;
                }
                bool match = true;
                for (std::string_view tok : tokens) {
                    if (e.name_lower.find(tok) == std::string::npos &&
                        e.id_lower.find(tok) == std::string::npos) {
                        match = false;
                        break;
                    }
                }
                if (match) {
                    st.filtered_res_indices.push_back(i);
                }
            }
            st.last_res_query = queryLower;
            st.last_res_filter_mode = effectiveFilter;
            st.last_res_index_gen = st.cached_index_gen;
            st.res_picker_highlight = 0;
        }

        const int totalMatches = static_cast<int>(st.filtered_res_indices.size());
        if (totalMatches > 0) {
            constexpr int kPageStep = 10;
            if (ImGui::IsKeyPressed(ImGuiKey_DownArrow)) {
                st.res_picker_highlight = std::min(totalMatches - 1, st.res_picker_highlight + 1);
                st.res_picker_scroll_to_highlight = true;
            } else if (ImGui::IsKeyPressed(ImGuiKey_UpArrow)) {
                st.res_picker_highlight = std::max(0, st.res_picker_highlight - 1);
                st.res_picker_scroll_to_highlight = true;
            } else if (ImGui::IsKeyPressed(ImGuiKey_PageDown)) {
                st.res_picker_highlight = std::min(totalMatches - 1, st.res_picker_highlight + kPageStep);
                st.res_picker_scroll_to_highlight = true;
            } else if (ImGui::IsKeyPressed(ImGuiKey_PageUp)) {
                st.res_picker_highlight = std::max(0, st.res_picker_highlight - kPageStep);
                st.res_picker_scroll_to_highlight = true;
            }
            st.res_picker_highlight = std::clamp(st.res_picker_highlight, 0, totalMatches - 1);
        }

        ImGui::TextDisabled("%d %s", totalMatches, totalMatches == 1 ? "resource" : "resources");
        ImGui::Separator();

        std::unordered_set<std::string> alreadyAddedIds;
        if (st.res_picker_for_target) {
            alreadyAddedIds.reserve(st.req.targets.size());
            for (const auto& t : st.req.targets) alreadyAddedIds.insert(t.resource_id);
        } else {
            alreadyAddedIds.reserve(st.req.inputs.size());
            for (const auto& inp : st.req.inputs) {
                if (inp.enabled) alreadyAddedIds.insert(inp.resource_id);
            }
        }

        auto chooseEntry = [&](uint32_t entryIdx) {
            const auto& entry = st.all_resources[entryIdx];
            if (st.res_picker_for_target) {
                addOrUpdateTarget(entry.id);
            } else {
                addOrUpdateInput(entry.id, /*enabled=*/true, /*unlimited=*/true, 0.0);
            }
            ImGui::CloseCurrentPopup();
        };

        if (totalMatches > 0 &&
            (ImGui::IsKeyPressed(ImGuiKey_Enter) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter))) {
            chooseEntry(st.filtered_res_indices[static_cast<size_t>(st.res_picker_highlight)]);
        }
        if (ImGui::IsKeyPressed(ImGuiKey_Escape)) {
            ImGui::CloseCurrentPopup();
        }

        const float rowH = std::max(24.0f, fontSize + 8.0f);
        if (ImGui::BeginChild("##gen_res_picker_list", ImVec2(kPickerWidth - 16.0f, kPickerListHeight), ImGuiChildFlags_None)) {
            if (st.res_picker_scroll_to_highlight && totalMatches > 0) {
                const float targetY = static_cast<float>(st.res_picker_highlight) * rowH;
                const float scrollY = ImGui::GetScrollY();
                const float winH = ImGui::GetWindowHeight();
                if (targetY < scrollY) {
                    ImGui::SetScrollY(targetY);
                } else if (targetY + rowH > scrollY + winH) {
                    ImGui::SetScrollY(std::max(0.0f, targetY + rowH - winH));
                }
                st.res_picker_scroll_to_highlight = false;
            }
            ImGuiListClipper clipper;
            clipper.Begin(totalMatches, rowH);
            while (clipper.Step()) {
                for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
                    const uint32_t entryIdx = st.filtered_res_indices[static_cast<size_t>(row)];
                    const auto& entry = st.all_resources[entryIdx];
                    const Resource& res = pkg.resources[entry.res_idx];
                    const bool isHi = (row == st.res_picker_highlight);
                    const bool isRaw = st.cached_index && st.cached_index->isNaturalRaw(entry.res_idx);
                    const bool isExplicitPackRaw = st.cached_index && st.cached_index->isExplicitRaw(entry.res_idx);
                    const bool isAdded = alreadyAddedIds.count(entry.id) > 0;

                    ImGui::PushID(static_cast<int>(entry.res_idx));
                    const ImVec2 rMin = ImGui::GetCursorScreenPos();
                    const float availW = std::max(60.0f, ImGui::GetContentRegionAvail().x);
                    if (ImGui::Selectable("##r_item", isHi, ImGuiSelectableFlags_None, ImVec2(availW, rowH))) {
                        chooseEntry(entryIdx);
                    }
                    if (ImGui::IsItemHovered()) {
                        st.res_picker_highlight = row;
                        if (isExplicitPackRaw) {
                            ImGui::SetTooltip("%s\nID: %s\nPack-declared raw resource", entry.name.c_str(), entry.id.c_str());
                        } else if (isRaw) {
                            ImGui::SetTooltip("%s\nID: %s\nNatural raw resource", entry.name.c_str(), entry.id.c_str());
                        } else {
                            ImGui::SetTooltip("%s\nID: %s", entry.name.c_str(), entry.id.c_str());
                        }
                    }

                    ImDrawList* dl = ImGui::GetWindowDrawList();
                    const float midY = rMin.y + rowH * 0.5f;
                    float x = rMin.x + 4.0f;
                    ImTextureID tex = IconCache::instance().getResourceIcon(m_iconPackageId, res);
                    dl->AddImage(tex, ImVec2(x, midY - iconSm * 0.5f), ImVec2(x + iconSm, midY + iconSm * 0.5f));
                    x += iconSm + 6.0f;

                    float rightEdge = rMin.x + availW - 4.0f;
                    auto drawRightTag = [&](const char* tagStr, const ImVec4& bg, const ImVec4& fg) {
                        const ImVec2 tSz = calcFontTextSize(uiFont, fontSize * 0.82f, tagStr);
                        const float pw = tSz.x + 8.0f;
                        const float ph = tSz.y + 2.0f;
                        rightEdge -= pw;
                        dl->AddRectFilled(ImVec2(rightEdge, midY - ph * 0.5f),
                                          ImVec2(rightEdge + pw, midY + ph * 0.5f),
                                          toU32Alpha(bg), 3.0f);
                        dl->AddText(uiFont, fontSize * 0.82f,
                                    ImVec2(rightEdge + 4.0f, midY - tSz.y * 0.5f),
                                    toU32Alpha(fg), tagStr);
                        rightEdge -= 5.0f;
                    };
                    if (isRaw) {
                        drawRightTag("Raw", pal.frameBg, pal.textMuted);
                    }
                    if (isAdded) {
                        drawRightTag("Added",
                                     ImVec4(pal.accent.x, pal.accent.y, pal.accent.z, pal.isDark ? 0.28f : 0.18f),
                                     pal.accent);
                    }

                    const std::string truncName = truncateForFontSize(
                        uiFont, fontSize, entry.name, std::max(20.0f, rightEdge - x));
                    const ImVec2 nSz = calcFontTextSize(uiFont, fontSize, truncName);
                    dl->AddText(uiFont, fontSize, ImVec2(x, midY - nSz.y * 0.5f),
                                toU32Alpha(pal.textPrimary), truncName.c_str());
                    ImGui::PopID();
                }
            }
        }
        ImGui::EndChild();
        ImGui::EndPopup();
    };

    // ------------------------------------------------------------------------
    // Left Pane: Configuration
    // ------------------------------------------------------------------------
    auto drawConfigPane = [&](float width, float height) {
        if (!ImGui::BeginChild("##gen_config_pane", ImVec2(width, height), ImGuiChildFlags_Borders)) {
            ImGui::EndChild();
            return;
        }

        const float actionBarH = frameH + 14.0f;
        if (ImGui::BeginChild("##gen_config_scroll", ImVec2(0.0f, -actionBarH), ImGuiChildFlags_None)) {
            // --- 1. Desired Outputs ---
            ImGui::AlignTextToFramePadding();
            ImGui::TextColored(pal.accent, "Desired Outputs");
            ImGui::SameLine();
            {
                const float btnW = ImGui::CalcTextSize("+ Add").x + 14.0f;
                const float rem = ImGui::GetContentRegionAvail().x;
                if (rem > btnW) ImGui::SetCursorPosX(ImGui::GetCursorPosX() + rem - btnW);
                if (ImGui::SmallButton("+ Add##gen_add_target")) {
                    st.res_picker_for_target = true;
                    st.res_picker_search[0] = '\0';
                    st.res_picker_highlight = 0;
                    st.res_picker_focus_search = true;
                    st.open_res_picker_popup = true;
                }
            }
            ImGui::Separator();

            if (st.req.targets.empty()) {
                ImGui::TextDisabled("No target outputs yet.");
            } else {
                int removeTargetIdx = -1;
                for (size_t ti = 0; ti < st.req.targets.size(); ++ti) {
                    auto& t = st.req.targets[ti];
                    ImGui::PushID(static_cast<int>(ti));
                    const Resource* res = pkg.findResource(t.resource_id);
                    const std::string resName = res && !res->name.empty() ? res->name : t.resource_id;

                    const float availW = ImGui::GetContentRegionAvail().x;
                    const float closeW = frameH;
                    const float modePillW = 44.0f;
                    const bool isCoProd = (t.mode == GeneratorTargetMode::CoProduct);
                    const std::string unitSuffix = isCoProd ? std::string{} : m_graph->formatResourceRateSuffix(t.resource_id);
                    const float suffixW = unitSuffix.empty() ? 0.0f : (ImGui::CalcTextSize(unitSuffix.c_str()).x + 4.0f);
                    const float mathW = std::clamp(availW * 0.30f, 60.0f, 106.0f);
                    const float autoLblW = mathW + suffixW;
                    const float nameMaxW = std::max(36.0f, availW - iconSm - modePillW - mathW - suffixW - closeW - 28.0f);

                    if (res) {
                        ImTextureID tex = IconCache::instance().getResourceIcon(m_iconPackageId, *res);
                        const ImVec2 p = ImGui::GetCursorScreenPos();
                        const float iy = p.y + (frameH - iconSm) * 0.5f;
                        ImGui::GetWindowDrawList()->AddImage(tex, ImVec2(p.x, iy), ImVec2(p.x + iconSm, iy + iconSm));
                        ImGui::Dummy(ImVec2(iconSm, frameH));
                        ImGui::SameLine(0.0f, 4.0f);
                    }

                    const std::string truncName = truncateForFontSize(uiFont, fontSize, resName, nameMaxW);
                    ImGui::AlignTextToFramePadding();
                    ImGui::TextUnformatted(truncName.c_str());
                    if (ImGui::IsItemHovered()) {
                        ImGui::SetTooltip("%s (%s)", resName.c_str(), t.resource_id.c_str());
                    }

                    ImGui::SameLine();
                    const float rightGroupW = modePillW + (isCoProd ? autoLblW : (mathW + suffixW)) + closeW + 14.0f;
                    const float curRem = ImGui::GetContentRegionAvail().x;
                    if (curRem > rightGroupW) {
                        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + curRem - rightGroupW);
                    }

                    // Per-target mode toggle pill (Fixed / Auto co-product), styled like Input Priority pills
                    {
                        const ImVec4 pillBg = isCoProd
                            ? ImVec4(pal.statusInfo.x, pal.statusInfo.y, pal.statusInfo.z, 0.25f)
                            : pal.frameBg;
                        const ImVec4 pillTxt = isCoProd ? pal.statusInfo : pal.textMuted;
                        ImGui::PushStyleColor(ImGuiCol_Button, pillBg);
                        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(pillBg.x, pillBg.y, pillBg.z, std::min(1.0f, pillBg.w + 0.18f)));
                        ImGui::PushStyleColor(ImGuiCol_Text, pillTxt);
                        if (ImGui::Button(isCoProd ? "Auto##t_mode" : "Fixed##t_mode", ImVec2(modePillW, frameH))) {
                            if (isCoProd) {
                                t.mode = GeneratorTargetMode::Fixed;
                                if (!std::isfinite(t.canonical_rate_per_s) || t.canonical_rate_per_s <= 0.0) {
                                    t.rate_unit = m_graph->getRateUnit();
                                    t.rate_expr = expr::formatNumberAsFormula(1.0);
                                    t.canonical_rate_per_s = m_graph->fromResourceDisplayRateInUnit(
                                        t.resource_id, 1.0, t.rate_unit);
                                }
                            } else {
                                t.mode = GeneratorTargetMode::CoProduct;
                            }
                            markMutated();
                        }
                        ImGui::PopStyleColor(3);
                        if (ImGui::IsItemHovered()) {
                            ImGui::SetTooltip(
                                "Fixed: produce this exact rate.\n"
                                "Auto (co-product): refine and export naturally coupled co-products\n"
                                "without buying extra primary ore (or maximize from capped inputs).");
                        }
                    }
                    ImGui::SameLine(0.0f, 4.0f);

                    if (isCoProd) {
                        ImGui::AlignTextToFramePadding();
                        const std::string autoText = truncateForFontSize(uiFont, fontSize, "Auto (co-product)", autoLblW);
                        ImGui::TextColored(pal.textMuted, "%s", autoText.c_str());
                        const float remAuto = autoLblW - ImGui::CalcTextSize(autoText.c_str()).x;
                        if (remAuto > 1.0f) {
                            ImGui::SameLine(0.0f, 0.0f);
                            ImGui::Dummy(ImVec2(remAuto, frameH));
                        }
                    } else {
                        MathEditSession& sess = st.target_math_sessions[t.resource_id];
                        MathInputConfig mcfg;
                        mcfg.label = "##t_rate";
                        mcfg.width = mathW;
                        mcfg.stored_formula = t.rate_expr;
                        mcfg.edit_formula = buildResourceRateEditExpr(
                            *m_graph, t.resource_id, t.rate_expr, t.rate_unit, t.canonical_rate_per_s);
                        const double dispVal = m_graph->toResourceDisplayRate(t.resource_id, t.canonical_rate_per_s);
                        if (auto si = m_graph->resourceSiUnitSpec(t.resource_id)) {
                            mcfg.display_value_text = numfmt::formatSiScaled(dispVal, *si, m_graph->getDisplayPrecision()).combined();
                            mcfg.eval_options.si_unit = si;
                        } else {
                            mcfg.display_value_text = numfmt::formatNumber(dispVal, m_graph->getDisplayPrecision());
                        }
                        mcfg.preview_unit_suffix = unitSuffix;
                        mcfg.eval_options.allow_negative = false;
                        mcfg.eval_options.min_value = 1e-9;
                        mcfg.display_precision = m_graph->getDisplayPrecision();
                        mcfg.allow_empty = false;

                        const MathInputResult mres = drawMathInput(sess, mcfg);
                        if (mres.committed && mres.valid && mres.value > 0.0) {
                            t.rate_expr = mres.current_text;
                            t.rate_unit = m_graph->getRateUnit();
                            t.canonical_rate_per_s = m_graph->fromResourceDisplayRateInUnit(
                                t.resource_id, mres.value, t.rate_unit);
                            markMutated();
                        }

                        if (!unitSuffix.empty()) {
                            ImGui::SameLine(0.0f, 3.0f);
                            ImGui::AlignTextToFramePadding();
                            ImGui::TextDisabled("%s", unitSuffix.c_str());
                        }
                    }

                    ImGui::SameLine(0.0f, 4.0f);
                    if (ui_icons::closeIconButton("##rm_t", frameH, toU32Alpha(pal.textMuted))) {
                        removeTargetIdx = static_cast<int>(ti);
                    }
                    if (ImGui::IsItemHovered()) {
                        ImGui::SetTooltip("Remove target");
                    }
                    ImGui::PopID();
                }
                if (removeTargetIdx >= 0) {
                    const std::string rmId = st.req.targets[static_cast<size_t>(removeTargetIdx)].resource_id;
                    st.req.targets.erase(st.req.targets.begin() + removeTargetIdx);
                    st.target_math_sessions.erase(rmId);
                    markMutated();
                }
            }

            ImGui::Spacing();

            // --- 2. Available Inputs (Auto Raw + Ready Intermediates, G2) ---
            ImGui::AlignTextToFramePadding();
            ImGui::TextColored(pal.accent, "Available Inputs");
            ImGui::SameLine();
            {
                const float btnW = ImGui::CalcTextSize("+ Add").x + 14.0f;
                const float rem = ImGui::GetContentRegionAvail().x;
                if (rem > btnW) ImGui::SetCursorPosX(ImGui::GetCursorPosX() + rem - btnW);
                if (ImGui::SmallButton("+ Add##gen_add_input")) {
                    st.res_picker_for_target = false;
                    st.res_picker_search[0] = '\0';
                    st.res_picker_filter_mode = 0;
                    st.res_picker_highlight = 0;
                    st.res_picker_focus_search = true;
                    st.open_res_picker_popup = true;
                }
            }
            ImGui::Separator();

            if (ImGui::Checkbox("Auto Raw Resources##gen_auto_raw", &st.req.auto_raw_inputs)) {
                markMutated();
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip(
                    "ON: Natural raw resources are available unlimited until capped or disabled (0).\n"
                    "OFF: Strict whitelist mode — only explicitly listed inputs below are available,\n"
                    "and disconnected zero-input loops (e.g. free crop/solar/magic islands) are pruned.");
            }
            if (!st.req.auto_raw_inputs) {
                ImGui::SameLine();
                drawStatusPill("Strict: Listed Only", pal.statusInfo);
                if (ImGui::IsItemHovered()) {
                    const size_t pruned = st.last_result ? st.last_result->stats.strict_pruned_recipes : 0;
                    if (pruned > 0) {
                        ImGui::SetTooltip(
                            "Strict mode restricts recipes to chains bootstrapped from your listed inputs.\n"
                            "Pruned %zu disconnected zero-input recipe(s) in the last solve.",
                            pruned);
                    } else {
                        ImGui::SetTooltip(
                            "Strict mode restricts recipes to chains bootstrapped from your listed inputs\n"
                            "and prunes disconnected zero-input loops.");
                    }
                }
            }

            // Collect explicitly configured inputs + auto-used raw inputs from last_result
            std::unordered_set<std::string> explicitInputIds;
            explicitInputIds.reserve(st.req.inputs.size());
            for (const auto& inp : st.req.inputs) {
                explicitInputIds.insert(inp.resource_id);
            }

            int removeInputIdx = -1;
            std::optional<std::pair<std::string, std::string>> pendingDisableInput;
            std::optional<std::string> pendingRestoreInput;
            size_t visibleExplicitInputs = 0;
            for (size_t ii = 0; ii < st.req.inputs.size(); ++ii) {
                auto& inp = st.req.inputs[ii];
                const std::string resId = inp.resource_id;
                const bool isNatRaw = st.cached_index ? st.cached_index->isNaturalRaw(resId) : inp.auto_added_raw;
                // Disabled natural raw resources live in the Blacklist tab only; do not clutter Available Inputs.
                if (!inp.enabled && isNatRaw) {
                    continue;
                }
                ++visibleExplicitInputs;
                ImGui::PushID(static_cast<int>(ii) + 10000);
                const Resource* res = pkg.findResource(resId);
                const std::string resName = res && !res->name.empty() ? res->name : resId;

                bool en = inp.enabled;
                if (ImGui::Checkbox("##inp_en", &en)) {
                    if (!en) {
                        pendingDisableInput = {resId, resName};
                    } else {
                        pendingRestoreInput = resId;
                    }
                }
                if (ImGui::IsItemHovered()) {
                    ImGui::SetTooltip(en ? (isNatRaw ? "Disable raw resource (move to Blacklist)"
                                                     : "Disable input (set limit to 0 & add to Blacklist)")
                                         : "Re-enable input (remove from Blacklist)");
                }

                ImGui::SameLine(0.0f, 4.0f);
                if (res) {
                    ImTextureID tex = IconCache::instance().getResourceIcon(m_iconPackageId, *res);
                    const ImVec2 p = ImGui::GetCursorScreenPos();
                    const float iy = p.y + (frameH - iconSm) * 0.5f;
                    ImGui::GetWindowDrawList()->AddImage(tex, ImVec2(p.x, iy), ImVec2(p.x + iconSm, iy + iconSm));
                    ImGui::Dummy(ImVec2(iconSm, frameH));
                    ImGui::SameLine(0.0f, 4.0f);
                }

                const float availW = ImGui::GetContentRegionAvail().x;
                const float closeW = frameH;
                const float mathW = std::clamp(availW * 0.28f, 52.0f, 88.0f);
                const char* prioBadge = generatorInputPriorityBadge(inp.priority);
                const float prioW = ImGui::CalcTextSize("25x").x + 10.0f;
                const char* tagText = isNatRaw ? "Raw" : "Ready";
                const float tagW = ImGui::CalcTextSize(tagText).x + 6.0f;
                const float nameMaxW = std::max(36.0f, availW - mathW - prioW - tagW - closeW - 22.0f);

                const std::string truncName = truncateForFontSize(uiFont, fontSize, resName, nameMaxW);
                ImGui::AlignTextToFramePadding();
                if (!inp.enabled) {
                    ImGui::TextDisabled("%s", truncName.c_str());
                } else {
                    ImGui::TextUnformatted(truncName.c_str());
                }
                if (ImGui::IsItemHovered()) {
                    const bool isPackRaw = st.cached_index && st.cached_index->isExplicitRaw(resId);
                    ImGui::SetTooltip("%s (%s)\n%s\nPriority: %s",
                                      resName.c_str(), inp.resource_id.c_str(),
                                      isPackRaw ? "Natural raw resource (declared raw by pack)"
                                                : (isNatRaw ? "Natural raw resource"
                                                            : "Ready intermediate (prioritized over upstream crafting)"),
                                      generatorInputPriorityLabel(inp.priority));
                }

                ImGui::SameLine();
                const float rightGroupW = tagW + prioW + mathW + closeW + 14.0f;
                const float rem = ImGui::GetContentRegionAvail().x;
                if (rem > rightGroupW) {
                    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + rem - rightGroupW);
                }

                ImGui::TextDisabled("%s", tagText);
                ImGui::SameLine(0.0f, 4.0f);

                // Inline Priority pill (Free 0x / Abundant 0.1x / Normal 1x / Scarce 5x / Precious 25x)
                {
                    ImVec4 pillBg = pal.frameBg;
                    ImVec4 pillTxt = pal.textMuted;
                    if (inp.priority == GeneratorInputPriority::Free) {
                        pillBg = ImVec4(pal.statusOk.x, pal.statusOk.y, pal.statusOk.z, 0.22f);
                        pillTxt = pal.statusOk;
                    } else if (inp.priority == GeneratorInputPriority::Abundant) {
                        pillBg = ImVec4(pal.statusInfo.x, pal.statusInfo.y, pal.statusInfo.z, 0.25f);
                        pillTxt = pal.statusInfo;
                    } else if (inp.priority == GeneratorInputPriority::Scarce) {
                        pillBg = ImVec4(pal.statusWarning.x, pal.statusWarning.y, pal.statusWarning.z, 0.25f);
                        pillTxt = pal.statusWarning;
                    } else if (inp.priority == GeneratorInputPriority::Precious) {
                        pillBg = ImVec4(pal.statusError.x, pal.statusError.y, pal.statusError.z, 0.28f);
                        pillTxt = pal.statusError;
                    }
                    ImGui::BeginDisabled(!inp.enabled || inp.custom_cost_weight.has_value());
                    ImGui::PushStyleColor(ImGuiCol_Button, pillBg);
                    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(pillBg.x, pillBg.y, pillBg.z, std::min(1.0f, pillBg.w + 0.18f)));
                    ImGui::PushStyleColor(ImGuiCol_Text, pillTxt);
                    const std::string pBtnLbl = std::string(prioBadge) + "##inp_prio";
                    if (ImGui::Button(pBtnLbl.c_str(), ImVec2(prioW, frameH))) {
                        switch (inp.priority) {
                            case GeneratorInputPriority::Normal:   inp.priority = GeneratorInputPriority::Scarce;   break;
                            case GeneratorInputPriority::Scarce:   inp.priority = GeneratorInputPriority::Precious; break;
                            case GeneratorInputPriority::Precious: inp.priority = GeneratorInputPriority::Abundant; break;
                            case GeneratorInputPriority::Abundant: inp.priority = GeneratorInputPriority::Free;     break;
                            case GeneratorInputPriority::Free:     inp.priority = GeneratorInputPriority::Normal;   break;
                        }
                        markMutated();
                    }
                    if (ImGui::IsItemClicked(ImGuiMouseButton_Right) && inp.priority != GeneratorInputPriority::Normal) {
                        inp.priority = GeneratorInputPriority::Normal;
                        markMutated();
                    }
                    ImGui::PopStyleColor(3);
                    ImGui::EndDisabled();
                    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                        if (inp.custom_cost_weight.has_value()) {
                            ImGui::SetTooltip("Overridden by Advanced custom cost weight (%.3g).",
                                              *inp.custom_cost_weight);
                        } else {
                            ImGui::SetTooltip("Priority: %s\nClick to cycle: 1x -> 5x (Scarce) -> 25x (Precious) -> 0.1x (Abundant) -> 0x (Free)\nRight-click to reset to Normal (1x).",
                                              generatorInputPriorityLabel(inp.priority));
                        }
                    }
                }
                ImGui::SameLine(0.0f, 4.0f);

                MathEditSession& sess = st.input_math_sessions[inp.resource_id];
                MathInputConfig mcfg;
                mcfg.label = "##inp_lim";
                mcfg.width = mathW;
                mcfg.placeholder = "inf";
                mcfg.allow_empty = true;
                mcfg.eval_options.allow_negative = false;
                mcfg.display_precision = m_graph->getDisplayPrecision();
                mcfg.preview_unit_suffix = m_graph->formatResourceRateSuffix(inp.resource_id);
                if (auto si = m_graph->resourceSiUnitSpec(inp.resource_id)) {
                    mcfg.eval_options.si_unit = si;
                }

                if (!inp.enabled) {
                    mcfg.stored_formula = "0";
                    mcfg.edit_formula = "0";
                    mcfg.display_value_text = "0";
                } else if (inp.unlimited) {
                    mcfg.stored_formula.clear();
                    mcfg.edit_formula.clear();
                    mcfg.display_value_text = "inf";
                } else {
                    mcfg.stored_formula = inp.limit_expr;
                    mcfg.edit_formula = buildResourceRateEditExpr(
                        *m_graph, inp.resource_id, inp.limit_expr, inp.limit_unit, inp.canonical_limit_per_s);
                    const double dispVal = m_graph->toResourceDisplayRate(inp.resource_id, inp.canonical_limit_per_s);
                    if (mcfg.eval_options.si_unit) {
                        mcfg.display_value_text = numfmt::formatSiScaled(dispVal, *mcfg.eval_options.si_unit, m_graph->getDisplayPrecision()).combined();
                    } else {
                        mcfg.display_value_text = numfmt::formatNumber(dispVal, m_graph->getDisplayPrecision());
                    }
                }

                const MathInputResult mres = drawMathInput(sess, mcfg);
                if (mres.committed) {
                    if (mres.is_empty) {
                        // Empty restores unlimited
                        inp.enabled = true;
                        inp.unlimited = true;
                        inp.limit_expr.clear();
                        inp.canonical_limit_per_s = 0.0;
                        removeBlacklistEntry(st.req, GeneratorBlacklistKind::ResourceInput, inp.resource_id);
                        markMutated();
                    } else if (mres.valid) {
                        if (mres.value <= 1e-12) {
                            pendingDisableInput = {resId, resName};
                        } else {
                            inp.enabled = true;
                            inp.unlimited = false;
                            inp.limit_expr = mres.current_text;
                            inp.limit_unit = m_graph->getRateUnit();
                            inp.canonical_limit_per_s = m_graph->fromResourceDisplayRateInUnit(
                                resId, mres.value, inp.limit_unit);
                            removeBlacklistEntry(st.req, GeneratorBlacklistKind::ResourceInput, resId);
                            markMutated();
                        }
                    }
                }

                ImGui::SameLine(0.0f, 4.0f);
                if (ui_icons::closeIconButton("##rm_inp", frameH, toU32Alpha(pal.textMuted))) {
                    removeInputIdx = static_cast<int>(ii);
                }
                if (ImGui::IsItemHovered()) {
                    ImGui::SetTooltip("Remove input entry");
                }
                ImGui::PopID();
            }
            if (pendingDisableInput.has_value()) {
                blacklistFromGenerator(GeneratorBlacklistKind::ResourceInput,
                                       pendingDisableInput->first, pendingDisableInput->second);
            } else if (pendingRestoreInput.has_value()) {
                restoreFromGeneratorBlacklist(GeneratorBlacklistKind::ResourceInput, *pendingRestoreInput);
            }
            if (removeInputIdx >= 0 && static_cast<size_t>(removeInputIdx) < st.req.inputs.size()) {
                const std::string rmId = st.req.inputs[static_cast<size_t>(removeInputIdx)].resource_id;
                removeBlacklistEntry(st.req, GeneratorBlacklistKind::ResourceInput, rmId);
                st.req.inputs.erase(st.req.inputs.begin() + removeInputIdx);
                st.input_math_sessions.erase(rmId);
                markMutated();
            }

            // Auto-used raw resources from the latest feasible result (G2)
            size_t visibleAutoUsedInputs = 0;
            if (st.req.auto_raw_inputs && st.last_result && st.last_result->status == GeneratorStatus::Success) {
                std::vector<GeneratorResourceRate> autoUsedToShow;
                for (const auto& ui : st.last_result->used_inputs) {
                    if (ui.is_natural_raw && explicitInputIds.count(ui.resource_id) == 0) {
                        autoUsedToShow.push_back(ui);
                    }
                }
                visibleAutoUsedInputs = autoUsedToShow.size();
                for (size_t ai = 0; ai < autoUsedToShow.size(); ++ai) {
                    const auto& ui = autoUsedToShow[ai];
                    ImGui::PushID(static_cast<int>(ai) + 20000);
                    const Resource* res = pkg.findResource(ui.resource_id);
                    const std::string resName = res && !res->name.empty() ? res->name : ui.resource_id;

                    bool en = true;
                    if (ImGui::Checkbox("##auto_en", &en) && !en) {
                        blacklistFromGenerator(GeneratorBlacklistKind::ResourceInput, ui.resource_id, resName);
                    }
                    if (ImGui::IsItemHovered()) {
                        ImGui::SetTooltip("Auto-used raw resource (%s).\nUncheck to disable (limit 0).",
                                          formatResourceDisplayRateWithUnit(*m_graph, ui.resource_id, ui.rate_per_s).c_str());
                    }

                    ImGui::SameLine(0.0f, 4.0f);
                    if (res) {
                        ImTextureID tex = IconCache::instance().getResourceIcon(m_iconPackageId, *res);
                        const ImVec2 p = ImGui::GetCursorScreenPos();
                        const float iy = p.y + (frameH - iconSm) * 0.5f;
                        ImGui::GetWindowDrawList()->AddImage(tex, ImVec2(p.x, iy), ImVec2(p.x + iconSm, iy + iconSm));
                        ImGui::Dummy(ImVec2(iconSm, frameH));
                        ImGui::SameLine(0.0f, 4.0f);
                    }

                    const float availW = ImGui::GetContentRegionAvail().x;
                    const float closeSpacerW = frameH;
                    const float mathW = std::clamp(availW * 0.34f, 58.0f, 96.0f);
                    const float tagW = ImGui::CalcTextSize("Auto").x + 8.0f;
                    const float nameMaxW = std::max(36.0f, availW - mathW - tagW - closeSpacerW - 18.0f);

                    const std::string truncName = truncateForFontSize(uiFont, fontSize, resName, nameMaxW);
                    ImGui::AlignTextToFramePadding();
                    ImGui::TextUnformatted(truncName.c_str());
                    if (ImGui::IsItemHovered()) {
                        const bool isPackRaw = st.cached_index && st.cached_index->isExplicitRaw(ui.resource_id);
                        ImGui::SetTooltip("%s (%s)\nUsed: %s\nType a number to cap, or 0 to disable.",
                                          resName.c_str(),
                                          isPackRaw ? "Pack-declared raw" : "Auto raw",
                                          formatResourceDisplayRateWithUnit(*m_graph, ui.resource_id, ui.rate_per_s).c_str());
                    }

                    ImGui::SameLine();
                    const float rightGroupW = tagW + mathW + closeSpacerW + 10.0f;
                    const float rem = ImGui::GetContentRegionAvail().x;
                    if (rem > rightGroupW) {
                        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + rem - rightGroupW);
                    }
                    ImGui::TextDisabled("Auto");
                    ImGui::SameLine(0.0f, 4.0f);

                    MathEditSession& sess = st.input_math_sessions[ui.resource_id];
                    MathInputConfig mcfg;
                    mcfg.label = "##auto_lim";
                    mcfg.width = mathW;
                    mcfg.placeholder = "inf";
                    mcfg.display_value_text = "inf";
                    mcfg.allow_empty = true;
                    mcfg.eval_options.allow_negative = false;
                    mcfg.display_precision = m_graph->getDisplayPrecision();
                    mcfg.preview_unit_suffix = m_graph->formatResourceRateSuffix(ui.resource_id);
                    if (auto si = m_graph->resourceSiUnitSpec(ui.resource_id)) {
                        mcfg.eval_options.si_unit = si;
                    }
                    const MathInputResult mres = drawMathInput(sess, mcfg);
                    if (mres.committed && !mres.is_empty && mres.valid) {
                        if (mres.value <= 1e-12) {
                            blacklistFromGenerator(GeneratorBlacklistKind::ResourceInput, ui.resource_id, resName);
                        } else {
                            const double capCanon = m_graph->fromResourceDisplayRate(ui.resource_id, mres.value);
                            addOrUpdateInput(ui.resource_id, /*enabled=*/true, /*unlimited=*/false,
                                             capCanon, mres.current_text);
                        }
                    }
                    ImGui::SameLine(0.0f, 4.0f);
                    ImGui::Dummy(ImVec2(closeSpacerW, 0.0f));
                    ImGui::PopID();
                }
            }

            if (visibleExplicitInputs == 0 && visibleAutoUsedInputs == 0) {
                ImGui::TextDisabled(st.req.auto_raw_inputs
                    ? "Natural raw inputs appear automatically after generating."
                    : "Strict mode: click + Add to allow specific inputs.");
            }

            ImGui::Spacing();
            ImGui::Separator();

            // --- 3. Objective & Byproduct Policy (G3, G11) ---
            const bool hasPowerLinearMetric =
                st.cached_index && st.cached_index->primaryPowerMetricId().has_value();
            const char* balancedLabel = hasPowerLinearMetric
                ? "Balanced (Raw + Machines + Power)"
                : "Balanced (Raw + Machines)";
            std::string objLabel = balancedLabel;
            switch (st.req.objective) {
                case GeneratorObjectiveKind::Balanced:           objLabel = balancedLabel; break;
                case GeneratorObjectiveKind::MinimizeRawInputs:  objLabel = "Minimize Raw Inputs"; break;
                case GeneratorObjectiveKind::MinimizeMachines:   objLabel = "Minimize Machines"; break;
                case GeneratorObjectiveKind::MinimizeNodes:      objLabel = "Minimize Nodes"; break;
                case GeneratorObjectiveKind::MinimizeByproducts: objLabel = "Minimize Byproducts"; break;
                case GeneratorObjectiveKind::CustomWeighted:     objLabel = "Custom Weights"; break;
                case GeneratorObjectiveKind::MinimizeMetric: {
                    objLabel = "Minimize " + st.req.objective_metric_id;
                    for (const auto& lm : st.linear_metrics) {
                        if (lm.metric_id == st.req.objective_metric_id) {
                            objLabel = "Minimize " + lm.label;
                            break;
                        }
                    }
                    break;
                }
            }

            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted("Objective");
            ImGui::SetNextItemWidth(-1.0f);
            if (ImGui::BeginCombo("##gen_objective", objLabel.c_str())) {
                auto objItem = [&](const char* lbl, GeneratorObjectiveKind kind, const std::string& metricId = {}) {
                    const bool sel = (st.req.objective == kind) &&
                                     (kind != GeneratorObjectiveKind::MinimizeMetric ||
                                      st.req.objective_metric_id == metricId);
                    if (ImGui::Selectable(lbl, sel) && !sel) {
                        st.req.objective = kind;
                        if (kind == GeneratorObjectiveKind::MinimizeMetric) {
                            st.req.objective_metric_id = metricId;
                        }
                        markMutated();
                    }
                    if (sel) ImGui::SetItemDefaultFocus();
                };
                objItem(balancedLabel, GeneratorObjectiveKind::Balanced);
                objItem("Minimize Raw Inputs", GeneratorObjectiveKind::MinimizeRawInputs);
                objItem("Minimize Machines", GeneratorObjectiveKind::MinimizeMachines);
                objItem("Minimize Nodes", GeneratorObjectiveKind::MinimizeNodes);
                for (const auto& lm : st.linear_metrics) {
                    const std::string lbl = "Minimize " + lm.label + "##obj_m_" + lm.metric_id;
                    objItem(lbl.c_str(), GeneratorObjectiveKind::MinimizeMetric, lm.metric_id);
                }
                objItem("Minimize Byproducts", GeneratorObjectiveKind::MinimizeByproducts);
                objItem("Custom Weights", GeneratorObjectiveKind::CustomWeighted);
                ImGui::EndCombo();
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip(
                    "Balanced (default): Minimizes raw inputs with scale-calibrated machine and power\n"
                    "regularization so gratuitous overclocking and slow exploits lose to practical lines.\n"
                    "Minimize Raw Inputs: Strictly minimizes raw resources regardless of machines/power.");
            }

            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted("Byproducts");
            ImGui::SetNextItemWidth(-1.0f);
            if (ImGui::BeginCombo("##gen_byproducts", byproductPolicyLabel(st.req.byproduct_policy))) {
                const GeneratorByproductPolicy policies[] = {
                    GeneratorByproductPolicy::AllowWithPenalty,
                    GeneratorByproductPolicy::MinimizeStrict,
                    GeneratorByproductPolicy::ForbidExcess
                };
                for (auto p : policies) {
                    const bool sel = (st.req.byproduct_policy == p);
                    if (ImGui::Selectable(byproductPolicyLabel(p), sel) && !sel) {
                        st.req.byproduct_policy = p;
                        markMutated();
                    }
                    if (sel) ImGui::SetItemDefaultFocus();
                }
                ImGui::EndCombo();
            }
            if (!st.req.forbid_excess_resources.empty()) {
                std::vector<std::string> sortedRecycled(
                    st.req.forbid_excess_resources.begin(), st.req.forbid_excess_resources.end());
                std::sort(sortedRecycled.begin(), sortedRecycled.end());
                ImGui::TextDisabled("Forced Recycle (%zu):", sortedRecycled.size());
                std::string removeRecycledId;
                for (size_t ri = 0; ri < sortedRecycled.size(); ++ri) {
                    const std::string& rid = sortedRecycled[ri];
                    const std::string rName = getResourceDisplayName(pkg, rid);
                    ImGui::PushID(static_cast<int>(ri) + 30000);
                    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(pal.statusInfo.x, pal.statusInfo.y, pal.statusInfo.z, 0.22f));
                    ImGui::PushStyleColor(ImGuiCol_Text, pal.statusInfo);
                    const std::string chipLbl = rName + " x##rm_rec_byp";
                    if (ImGui::SmallButton(chipLbl.c_str())) {
                        removeRecycledId = rid;
                    }
                    ImGui::PopStyleColor(2);
                    if (ImGui::IsItemHovered()) {
                        ImGui::SetTooltip("Excess forbidden for '%s'. Click to allow excess again.", rName.c_str());
                    }
                    ImGui::PopID();
                }
                if (!removeRecycledId.empty()) {
                    st.req.forbid_excess_resources.erase(removeRecycledId);
                    markMutated();
                }
            }

            // Simplicity Tolerance slider (G11): shown for continuous objectives (Raw, Metric, Byproducts, Custom)
            const bool showSimplicitySlider =
                (st.req.objective != GeneratorObjectiveKind::MinimizeMachines) &&
                (st.req.objective != GeneratorObjectiveKind::MinimizeNodes);
            if (showSimplicitySlider) {
                ImGui::AlignTextToFramePadding();
                ImGui::TextUnformatted("Simplicity Tolerance");
                ImGui::BeginDisabled(!st.req.enable_milp);
                float tolPct = static_cast<float>(std::clamp(st.req.simplicity_tolerance * 100.0, 0.0, 25.0));
                ImGui::SetNextItemWidth(-1.0f);
                ImGui::SliderFloat("##gen_simplicity_tol", &tolPct, 0.0f, 25.0f, "%.0f%%");
                if (ImGui::IsItemEdited()) {
                    st.req.simplicity_tolerance = std::clamp(static_cast<double>(tolPct) / 100.0, 0.0, 0.5);
                }
                if (ImGui::IsItemDeactivatedAfterEdit()) {
                    st.req.simplicity_tolerance = std::clamp(static_cast<double>(tolPct) / 100.0, 0.0, 0.5);
                    markMutated();
                }
                ImGui::EndDisabled();
                if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                    ImGui::SetTooltip(
                        "Allow up to +%.0f%% extra primary cost to choose a cleaner factory with fewer recipe nodes and built machines.\n"
                        "0%% enforces the strict primary optimum (still removing degenerate splits). Default: 5%%.",
                        tolPct);
                }
            }

            if (ImGui::Checkbox("Allow Disposal Sinks##gen_sinks", &st.req.allow_disposal_sinks)) {
                markMutated();
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Allow voiding / sink recipes (zero outputs) to consume unwanted byproducts.");
            }
            if (ImGui::Checkbox("Include Extractor Nodes##gen_extractors", &st.req.include_extractor_nodes)) {
                markMutated();
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Place mining/pumping extractor machines instead of compact Import terminals.");
            }
            if (ImGui::Checkbox("Preferred Machines Only##gen_pref_only", &st.req.preferred_machines_only)) {
                markMutated();
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Restrict multi-machine recipes to your starred preferred machines when available.");
            }

            // Quick Machine Blacklist Preset selector (shown when pack has saved presets or disabled machines)
            if (!pkg.game.id.empty()) {
                const auto& packPresets = SettingsManager::instance().getGeneratorBlacklistPresets(pkg.game.id);
                const std::vector<std::string> curDisabledMachines = getCurrentGeneratorBlacklistedMachines();
                if (!packPresets.empty() || !curDisabledMachines.empty()) {
                    std::string activePresetLabel = "None";
                    if (!curDisabledMachines.empty()) {
                        bool matchedPreset = false;
                        for (const auto& p : packPresets) {
                            std::vector<std::string> resolved;
                            resolved.reserve(p.machine_ids.size());
                            for (const auto& mid : p.machine_ids) {
                                const std::string r = pkg.resolveMachineId(mid);
                                if (pkg.findMachine(r)) resolved.push_back(r);
                            }
                            std::sort(resolved.begin(), resolved.end());
                            resolved.erase(std::unique(resolved.begin(), resolved.end()), resolved.end());
                            if (resolved == curDisabledMachines) {
                                activePresetLabel = p.name + " (" + std::to_string(curDisabledMachines.size()) + ")";
                                matchedPreset = true;
                                break;
                            }
                        }
                        if (!matchedPreset) {
                            activePresetLabel = "Custom (" + std::to_string(curDisabledMachines.size()) + " disabled)";
                        }
                    }

                    ImGui::AlignTextToFramePadding();
                    ImGui::TextUnformatted("Machine Blacklist Preset");
                    ImGui::SetNextItemWidth(-1.0f);
                    if (ImGui::BeginCombo("##gen_mach_preset_combo", activePresetLabel.c_str())) {
                        const bool isNone = curDisabledMachines.empty();
                        if (ImGui::Selectable("None (Allow All Machines)##gp_none", isNone) && !isNone) {
                            clearGeneratorMachineBlacklist();
                        }
                        if (!packPresets.empty()) {
                            ImGui::Separator();
                            for (size_t pi = 0; pi < packPresets.size(); ++pi) {
                                const auto& p = packPresets[pi];
                                ImGui::PushID(static_cast<int>(pi));
                                std::string itemLbl = p.name + " (" + std::to_string(p.machine_ids.size()) + ")";
                                const bool sel = (activePresetLabel == itemLbl);
                                if (ImGui::Selectable(itemLbl.c_str(), sel)) {
                                    applyGeneratorMachineBlacklistPreset(p.name, /*merge=*/false);
                                }
                                if (ImGui::IsItemHovered() && !p.machine_ids.empty()) {
                                    std::string tip = "Replaces disabled machines with:\n";
                                    const size_t showN = std::min<size_t>(p.machine_ids.size(), 12);
                                    for (size_t mi = 0; mi < showN; ++mi) {
                                        const std::string r = pkg.resolveMachineId(p.machine_ids[mi]);
                                        const Machine* m = pkg.findMachine(r);
                                        tip += "  - " + ((m && !m->name.empty()) ? m->name : r) + "\n";
                                    }
                                    if (p.machine_ids.size() > showN) {
                                        tip += "  ... +" + std::to_string(p.machine_ids.size() - showN) + " more";
                                    }
                                    ImGui::SetTooltip("%s", tip.c_str());
                                }
                                ImGui::PopID();
                            }
                        }
                        ImGui::Separator();
                        if (ImGui::Selectable("Manage / Save Presets...##gp_manage", false)) {
                            st.open_blacklist_presets_popup = true;
                            st.preset_name_focus = true;
                            st.preset_name_buf[0] = '\0';
                        }
                        ImGui::EndCombo();
                    }
                }
            }

            // --- 4. Pack Filters (recipe_picker.filters, G8) ---
            if (!pkg.recipe_picker.filters.empty()) {
                const size_t activeFilterCount = st.req.picker_filters.activeCount();
                char hdr[96];
                if (activeFilterCount > 0) {
                    std::snprintf(hdr, sizeof(hdr), "Pack Filters (%zu)###gen_pack_filters", activeFilterCount);
                } else {
                    std::snprintf(hdr, sizeof(hdr), "Pack Filters###gen_pack_filters");
                }
                const bool packFiltersOpen = ImGui::TreeNode(hdr);
                if (ImGui::IsItemHovered()) {
                    ImGui::SetTooltip(
                        "Pack Filters apply to every recipe in the generated chain, not just the target.");
                }
                if (packFiltersOpen) {
                    if (activeFilterCount > 0) {
                        if (ImGui::SmallButton("Reset Filters##gen_reset_pf")) {
                            st.req.picker_filters.clear();
                            st.range_filter_bufs.clear();
                            markMutated();
                        }
                    }
                    for (size_t fi = 0; fi < pkg.recipe_picker.filters.size(); ++fi) {
                        const auto& fdef = pkg.recipe_picker.filters[fi];
                        ImGui::PushID(static_cast<int>(fi));
                        if (fdef.type == gamedata::RecipePickerFilterType::Enum) {
                            const gamedata::OptionSet* oset = pkg.findOptionSet(fdef.option_set);
                            std::string& selKey = st.req.picker_filters.enum_filters[fdef.id];
                            std::string preview = selKey.empty()
                                ? "Any"
                                : getOptionDisplayLabel(oset, selKey);
                            ImGui::TextDisabled("%s", fdef.label.c_str());
                            ImGui::SetNextItemWidth(-1.0f);
                            if (ImGui::BeginCombo("##gpf_enum", preview.c_str())) {
                                if (fdef.allow_none) {
                                    const bool isSel = selKey.empty();
                                    if (ImGui::Selectable("Any", isSel) && !isSel) {
                                        selKey.clear();
                                        markMutated();
                                    }
                                }
                                if (oset) {
                                    for (const auto& opt : oset->options) {
                                        const bool isSel = (selKey == opt.key);
                                        const std::string& lbl = opt.label.empty() ? opt.key : opt.label;
                                        if (ImGui::Selectable(lbl.c_str(), isSel) && !isSel) {
                                            selKey = opt.key;
                                            markMutated();
                                        }
                                    }
                                }
                                ImGui::EndCombo();
                            }
                            if (ImGui::IsItemHovered()) {
                                std::string tip = fdef.label +
                                    " filter (applied to every recipe in the generated chain, not just the target).";
                                if (!fdef.notes.empty()) {
                                    tip += "\n";
                                    tip += fdef.notes;
                                }
                                ImGui::SetTooltip("%s", tip.c_str());
                            }
                            if (selKey.empty()) {
                                st.req.picker_filters.enum_filters.erase(fdef.id);
                            }
                        } else if (fdef.type == gamedata::RecipePickerFilterType::Tristate) {
                            auto& tri = st.req.picker_filters.tristate_filters[fdef.id];
                            std::string btnLbl = fdef.label + ": ";
                            int pushed = 0;
                            if (tri == gamedata::RecipePickerTristate::No) {
                                btnLbl += "Exclude";
                                ImGui::PushStyleColor(ImGuiCol_Button, pal.statusWarning);
                                ImGui::PushStyleColor(ImGuiCol_Text, ui_icons::contrastingTextColor(pal.statusWarning));
                                pushed = 2;
                            } else if (tri == gamedata::RecipePickerTristate::Yes) {
                                btnLbl += "Only";
                                ImGui::PushStyleColor(ImGuiCol_Button, pal.accent);
                                ImGui::PushStyleColor(ImGuiCol_Text, ui_icons::contrastingTextColor(pal.accent));
                                pushed = 2;
                            } else {
                                btnLbl += "Any";
                            }
                            if (ImGui::SmallButton(btnLbl.c_str())) {
                                tri = cycleGeneratorTristateFilter(tri);
                                markMutated();
                            }
                            if (ImGui::IsItemClicked(ImGuiMouseButton_Right) &&
                                tri != gamedata::RecipePickerTristate::Any) {
                                tri = gamedata::RecipePickerTristate::Any;
                                markMutated();
                            }
                            if (pushed > 0) ImGui::PopStyleColor(pushed);
                            if (ImGui::IsItemHovered()) {
                                std::string tip = fdef.label +
                                    " filter (applied to all recipes in the generated chain).\n"
                                    "Left-click: Any -> Exclude -> Only | Right-click: reset to Any.";
                                if (!fdef.notes.empty()) {
                                    tip += "\n";
                                    tip += fdef.notes;
                                }
                                ImGui::SetTooltip("%s", tip.c_str());
                            }
                            if (tri == gamedata::RecipePickerTristate::Any) {
                                st.req.picker_filters.tristate_filters.erase(fdef.id);
                            }
                        } else if (fdef.type == gamedata::RecipePickerFilterType::Range) {
                            auto& bufs = st.range_filter_bufs[fdef.id];
                            auto& rng = st.req.picker_filters.range_filters[fdef.id];
                            ImGui::TextDisabled("%s%s%s", fdef.label.c_str(),
                                                fdef.unit.empty() ? "" : " (",
                                                fdef.unit.empty() ? "" : (fdef.unit + ")").c_str());
                            char minBuf[32] = {};
                            std::snprintf(minBuf, sizeof(minBuf), "%s", bufs.first.c_str());
                            ImGui::SetNextItemWidth(70.0f);
                            if (ImGui::InputTextWithHint("##grmin", "Min", minBuf, sizeof(minBuf),
                                                         ImGuiInputTextFlags_EnterReturnsTrue) ||
                                ImGui::IsItemDeactivatedAfterEdit()) {
                                bufs.first = minBuf;
                                rng.min_val = parseOptionalFiniteDouble(bufs.first);
                                markMutated();
                            }
                            ImGui::SameLine(0.0f, 4.0f);
                            ImGui::TextDisabled("-");
                            ImGui::SameLine(0.0f, 4.0f);
                            char maxBuf[32] = {};
                            std::snprintf(maxBuf, sizeof(maxBuf), "%s", bufs.second.c_str());
                            ImGui::SetNextItemWidth(70.0f);
                            if (ImGui::InputTextWithHint("##grmax", "Max", maxBuf, sizeof(maxBuf),
                                                         ImGuiInputTextFlags_EnterReturnsTrue) ||
                                ImGui::IsItemDeactivatedAfterEdit()) {
                                bufs.second = maxBuf;
                                rng.max_val = parseOptionalFiniteDouble(bufs.second);
                                markMutated();
                            }
                            if (!rng.active()) {
                                st.req.picker_filters.range_filters.erase(fdef.id);
                            }
                        }
                        ImGui::PopID();
                    }
                    ImGui::TreePop();
                }
            }

            // --- 5. Node Parameter Defaults (default_param_overrides + Pareto (Auto) enums, G8) ---
            if (!pkg.parameters.empty()) {
                const size_t ovCount =
                    st.req.default_param_overrides.size() +
                    st.req.auto_enum_params.size() +
                    st.req.fixed_default_enum_params.size();
                char hdr[96];
                if (ovCount > 0) {
                    std::snprintf(hdr, sizeof(hdr), "Node Parameter Defaults (%zu)###gen_param_defs", ovCount);
                } else {
                    std::snprintf(hdr, sizeof(hdr), "Node Parameter Defaults###gen_param_defs");
                }
                if (ImGui::TreeNode(hdr)) {
                    if (ovCount > 0 && ImGui::SmallButton("Reset All Defaults##gen_reset_pdefs")) {
                        st.req.default_param_overrides.clear();
                        st.req.auto_enum_params.clear();
                        st.req.fixed_default_enum_params.clear();
                        st.param_math_sessions.clear();
                        markMutated();
                    }
                    const gamedata::ResolvedGlobals& activeGlobals = m_graph->getResolvedGlobals();
                    for (const auto& pdef : pkg.parameters) {
                        ImGui::PushID(pdef.id.c_str());
                        auto ovIt = st.req.default_param_overrides.find(pdef.id);
                        const bool inFixedOv = (ovIt != st.req.default_param_overrides.end());
                        const bool inAutoSet =
                            (pdef.type == gamedata::ParameterType::Enum) &&
                            (st.req.auto_enum_params.count(pdef.id) > 0);
                        const bool inPackDefSet =
                            (pdef.type == gamedata::ParameterType::Enum) &&
                            (st.req.fixed_default_enum_params.count(pdef.id) > 0);
                        const bool isAutoTierEnum =
                            (pdef.type == gamedata::ParameterType::Enum) &&
                            isPackAutoTierEnumParam(pkg, pdef, activeGlobals);

                        bool overridden = inFixedOv || inAutoSet || inPackDefSet;
                        const std::string pLabel = pdef.label.empty() ? pdef.id : pdef.label;

                        if (ImGui::Checkbox(("##ov_" + pdef.id).c_str(), &overridden)) {
                            if (overridden) {
                                if (pdef.type == gamedata::ParameterType::Enum && !isAutoTierEnum) {
                                    st.req.auto_enum_params.insert(pdef.id);
                                    st.req.default_param_overrides.erase(pdef.id);
                                    st.req.fixed_default_enum_params.erase(pdef.id);
                                    ovIt = st.req.default_param_overrides.end();
                                } else {
                                    st.req.default_param_overrides[pdef.id] = defaultFallbackParamValue(pdef);
                                    st.req.auto_enum_params.erase(pdef.id);
                                    st.req.fixed_default_enum_params.erase(pdef.id);
                                    ovIt = st.req.default_param_overrides.find(pdef.id);
                                }
                            } else {
                                st.req.default_param_overrides.erase(pdef.id);
                                st.req.auto_enum_params.erase(pdef.id);
                                st.req.fixed_default_enum_params.erase(pdef.id);
                                st.param_math_sessions.erase(pdef.id);
                                ovIt = st.req.default_param_overrides.end();
                            }
                            markMutated();
                        }
                        ImGui::SameLine(0.0f, 4.0f);
                        if (!overridden) {
                            if (isAutoTierEnum && st.req.auto_expand_tier_enums) {
                                ImGui::TextDisabled("%s (Auto — Pareto)", pLabel.c_str());
                                if (ImGui::IsItemHovered()) {
                                    ImGui::SetTooltip(
                                        "Automatically explores allowed tiers up to the active progression tier cap,\n"
                                        "preserving Pareto tradeoffs (speed, power, tier-gated byproducts) and\n"
                                        "right-sizing <1 built machines down to the lowest fitting tier.\n"
                                        "Check the box to pin a fixed tier or force Pack Default.");
                                }
                            } else {
                                ImGui::TextDisabled("%s (pack default)", pLabel.c_str());
                            }
                        } else if (pdef.type == gamedata::ParameterType::Enum) {
                            const gamedata::OptionSet* oset = pkg.findOptionSet(pdef.option_set);
                            const bool curAuto = (st.req.auto_enum_params.count(pdef.id) > 0);
                            const bool curPackDef = (st.req.fixed_default_enum_params.count(pdef.id) > 0);
                            std::string curKey;
                            if (!curAuto && !curPackDef && ovIt != st.req.default_param_overrides.end() &&
                                ovIt->second.isString()) {
                                curKey = ovIt->second.asString();
                            }
                            std::string preview;
                            if (curAuto) {
                                preview = "(Auto — Optimize)";
                            } else if (curPackDef) {
                                preview = "(Pack Default)";
                            } else {
                                preview = curKey.empty()
                                    ? "(None)"
                                    : getOptionDisplayLabel(oset, curKey);
                            }
                            ImGui::TextUnformatted(pLabel.c_str());
                            ImGui::Indent(20.0f);
                            ImGui::SetNextItemWidth(-1.0f);
                            if (ImGui::BeginCombo("##pe", preview.c_str())) {
                                if (ImGui::Selectable("(Auto — Optimize)", curAuto) && !curAuto) {
                                    st.req.auto_enum_params.insert(pdef.id);
                                    st.req.default_param_overrides.erase(pdef.id);
                                    st.req.fixed_default_enum_params.erase(pdef.id);
                                    markMutated();
                                }
                                if (ImGui::Selectable("(Pack Default)", curPackDef) && !curPackDef) {
                                    st.req.fixed_default_enum_params.insert(pdef.id);
                                    st.req.default_param_overrides.erase(pdef.id);
                                    st.req.auto_enum_params.erase(pdef.id);
                                    markMutated();
                                }
                                if (oset && !oset->options.empty()) {
                                    ImGui::Separator();
                                    for (const auto& opt : oset->options) {
                                        const bool isSel = (!curAuto && !curPackDef && curKey == opt.key);
                                        const std::string& lbl = opt.label.empty() ? opt.key : opt.label;
                                        if (ImGui::Selectable(lbl.c_str(), isSel) && !isSel) {
                                            st.req.default_param_overrides[pdef.id] =
                                                gamedata::ParamValue::string(opt.key);
                                            st.req.auto_enum_params.erase(pdef.id);
                                            st.req.fixed_default_enum_params.erase(pdef.id);
                                            markMutated();
                                        }
                                    }
                                }
                                ImGui::EndCombo();
                            }
                            ImGui::Unindent(20.0f);
                        } else if (ovIt != st.req.default_param_overrides.end()) {
                            gamedata::ParamValue& val = ovIt->second;
                            ImGui::TextUnformatted(pLabel.c_str());
                            ImGui::Indent(20.0f);
                            switch (pdef.type) {
                                case gamedata::ParameterType::Bool: {
                                    bool b = val.isBool() ? val.asBool() : false;
                                    if (ImGui::Checkbox("Enabled##pb", &b)) {
                                        val = gamedata::ParamValue::boolean(b);
                                        markMutated();
                                    }
                                    break;
                                }
                                case gamedata::ParameterType::Number:
                                case gamedata::ParameterType::Int: {
                                    double cur = val.isNumber() ? val.asNumber() : 0.0;
                                    MathScalarWidgetConfig cfg;
                                    cfg.label = "##pn";
                                    cfg.is_int = (pdef.type == gamedata::ParameterType::Int);
                                    cfg.widget = normalizeWidgetForType(
                                        pdef.type, pdef.ui.widget,
                                        pdef.min.is_present && pdef.min.is_literal &&
                                        pdef.max.is_present && pdef.max.is_literal);
                                    cfg.width = -1.0f;
                                    cfg.current_value = cur;
                                    cfg.has_min = pdef.min.is_present && pdef.min.is_literal;
                                    cfg.min_val = cfg.has_min ? pdef.min.literal_value : 0.0;
                                    cfg.has_max = pdef.max.is_present && pdef.max.is_literal;
                                    cfg.max_val = cfg.has_max ? pdef.max.literal_value : 0.0;
                                    cfg.step = pdef.step > 0.0 ? pdef.step : 1.0;
                                    cfg.unit_suffix = pdef.unit;
                                    cfg.display_precision = m_graph->getDisplayPrecision();
                                    const MathScalarWidgetResult mr = drawMathScalarWidget(st.param_math_sessions[pdef.id], cfg);
                                    if (mr.committed || mr.discrete_commit) {
                                        val = gamedata::ParamValue::number(cfg.is_int ? std::round(mr.value) : mr.value);
                                        markMutated();
                                    }
                                    break;
                                }
                                case gamedata::ParameterType::Enum:
                                    break;
                                case gamedata::ParameterType::ResourceChoice: {
                                    std::string curRes = val.isString() ? val.asString() : std::string{};
                                    std::string preview = curRes.empty()
                                        ? "(None)"
                                        : getResourceDisplayName(pkg, curRes);
                                    ImGui::SetNextItemWidth(-1.0f);
                                    if (ImGui::BeginCombo("##prc", preview.c_str())) {
                                        if (pdef.allow_empty) {
                                            const bool isSel = curRes.empty();
                                            if (ImGui::Selectable("(None)", isSel) && !isSel) {
                                                val = gamedata::ParamValue::string("");
                                                markMutated();
                                            }
                                        }
                                        for (const std::string& cid : pdef.candidate_resources) {
                                            const bool isSel = (curRes == cid);
                                            const std::string lbl = getResourceDisplayName(pkg, cid);
                                            if (ImGui::Selectable(lbl.c_str(), isSel) && !isSel) {
                                                val = gamedata::ParamValue::string(cid);
                                                markMutated();
                                            }
                                        }
                                        ImGui::EndCombo();
                                    }
                                    break;
                                }
                                case gamedata::ParameterType::Slots: {
                                    const gamedata::OptionSet* oset = pkg.findOptionSet(pdef.option_set);
                                    std::vector<std::optional<std::string>> slots = val.isSlots()
                                        ? val.asSlots()
                                        : std::vector<std::optional<std::string>>{};
                                    const size_t targetCount = pdef.count.is_literal
                                        ? static_cast<size_t>(std::clamp<int64_t>(std::llround(pdef.count.literal_value), 1, 8))
                                        : std::max<size_t>(1, slots.size());
                                    if (slots.size() != targetCount) {
                                        slots.resize(targetCount, std::nullopt);
                                        val = gamedata::ParamValue::slots(slots);
                                    }
                                    for (size_t si = 0; si < slots.size(); ++si) {
                                        ImGui::PushID(static_cast<int>(si));
                                        std::string prev = slots[si].has_value()
                                            ? getOptionDisplayLabel(oset, *slots[si])
                                            : "(Empty)";
                                        ImGui::SetNextItemWidth(-1.0f);
                                        if (ImGui::BeginCombo("##pslot", prev.c_str())) {
                                            if (pdef.allow_empty) {
                                                const bool isSel = !slots[si].has_value();
                                                if (ImGui::Selectable("(Empty)", isSel) && !isSel) {
                                                    slots[si] = std::nullopt;
                                                    val = gamedata::ParamValue::slots(slots);
                                                    markMutated();
                                                }
                                            }
                                            if (oset) {
                                                for (const auto& opt : oset->options) {
                                                    const bool isSel = (slots[si].has_value() && *slots[si] == opt.key);
                                                    const std::string& lbl = opt.label.empty() ? opt.key : opt.label;
                                                    if (ImGui::Selectable(lbl.c_str(), isSel) && !isSel) {
                                                        slots[si] = opt.key;
                                                        val = gamedata::ParamValue::slots(slots);
                                                        markMutated();
                                                    }
                                                }
                                            }
                                            ImGui::EndCombo();
                                        }
                                        ImGui::PopID();
                                    }
                                    break;
                                }
                            }
                            ImGui::Unindent(20.0f);
                        }
                        ImGui::PopID();
                    }
                    ImGui::TreePop();
                }
            }

            // --- 6. Advanced Weights & Solver Overrides (collapsed by default, G3 & G11) ---
            const ImGuiTreeNodeFlags advFlags =
                (st.req.objective == GeneratorObjectiveKind::CustomWeighted)
                    ? ImGuiTreeNodeFlags_DefaultOpen
                    : ImGuiTreeNodeFlags_None;
            if (ImGui::TreeNodeEx("Advanced Weights & Solver###gen_adv_weights", advFlags)) {
                if (ImGui::Checkbox("Discrete Simplification (MILP)##gen_enable_milp",
                                    &st.req.enable_milp)) {
                    markMutated();
                }
                if (ImGui::IsItemHovered()) {
                    ImGui::SetTooltip("Uses integer programming (SCIP/CBC) to minimize discrete recipe nodes and built machines.\nDisable to compare against the pure continuous LP baseline.");
                }

                ImGui::BeginDisabled(!st.req.enable_milp);
                {
                    float lam = static_cast<float>(st.req.milp_node_weight);
                    ImGui::SetNextItemWidth(100.0f);
                    ImGui::DragFloat("Node Weight##gen_milp_lam", &lam, 0.1f, 0.0f, 50.0f, "%.2g");
                    if (ImGui::IsItemEdited()) {
                        st.req.milp_node_weight = std::clamp(static_cast<double>(lam), 0.0, 1000.0);
                    }
                    if (ImGui::IsItemDeactivatedAfterEdit()) {
                        st.req.milp_node_weight = std::clamp(static_cast<double>(lam), 0.0, 1000.0);
                        markMutated();
                    }
                    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                        ImGui::SetTooltip("How strongly Stage 3 simplification favors fewer distinct recipe nodes over normalized machine count (default: 4).");
                    }

                    int tMs = st.req.milp_time_limit_ms;
                    ImGui::SetNextItemWidth(100.0f);
                    ImGui::DragInt("MILP Time Limit (ms)##gen_milp_ms", &tMs, 50.0f, 100, 10000);
                    if (ImGui::IsItemEdited()) {
                        st.req.milp_time_limit_ms = std::clamp(tMs, 50, 60000);
                    }
                    if (ImGui::IsItemDeactivatedAfterEdit()) {
                        st.req.milp_time_limit_ms = std::clamp(tMs, 50, 60000);
                        markMutated();
                    }
                    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                        ImGui::SetTooltip("Maximum wall-clock time spent refining discrete MILP simplification before using the best feasible solution found (default: 1500 ms).");
                    }
                }
                ImGui::EndDisabled();

                const bool hasNonDefaultSolver =
                    !st.req.enable_milp ||
                    std::abs(st.req.simplicity_tolerance - GeneratorRequest::kDefaultSimplicityTolerance) > 1e-6 ||
                    std::abs(st.req.milp_node_weight - GeneratorRequest::kDefaultMilpNodeWeight) > 1e-6 ||
                    st.req.milp_time_limit_ms != GeneratorRequest::kDefaultMilpTimeLimitMs;
                if (hasNonDefaultSolver && ImGui::SmallButton("Reset Solver Defaults##gen_reset_milp")) {
                    st.req.enable_milp = true;
                    st.req.simplicity_tolerance = GeneratorRequest::kDefaultSimplicityTolerance;
                    st.req.milp_node_weight = GeneratorRequest::kDefaultMilpNodeWeight;
                    st.req.milp_time_limit_ms = GeneratorRequest::kDefaultMilpTimeLimitMs;
                    st.req.milp_relative_gap = GeneratorRequest::kDefaultMilpRelativeGap;
                    markMutated();
                }

                ImGui::Separator();

                if (ImGui::Checkbox("Normalize Fluid/Item Scales##gen_norm_kind",
                                    &st.req.weights.normalize_resource_kinds)) {
                    markMutated();
                }
                if (ImGui::IsItemHovered()) {
                    ImGui::SetTooltip("Scales fluid/gas vs item magnitudes by pack median so 1000 L Water does not outweigh rare items.");
                }

                if (st.req.objective != GeneratorObjectiveKind::CustomWeighted) {
                    ImGui::TextDisabled("Multi-objective weights apply under Custom Weights:");
                    if (ImGui::SmallButton("Switch to Custom Weights##gen_sw_custom")) {
                        st.req.objective = GeneratorObjectiveKind::CustomWeighted;
                        markMutated();
                    }
                }

                auto weightDrag = [&](const char* label, double& wVal) {
                    float f = static_cast<float>(wVal);
                    ImGui::SetNextItemWidth(100.0f);
                    ImGui::DragFloat(label, &f, 0.05f, 0.0f, 1000.0f, "%.3g");
                    if (ImGui::IsItemDeactivatedAfterEdit()) {
                        wVal = std::max(0.0, static_cast<double>(f));
                        if (st.req.objective == GeneratorObjectiveKind::CustomWeighted) {
                            markMutated();
                        }
                    } else if (ImGui::IsItemEdited()) {
                        wVal = std::max(0.0, static_cast<double>(f));
                    }
                };
                weightDrag("Raw Inputs##w_raw", st.req.weights.raw_input_weight);
                weightDrag("Machines##w_mach", st.req.weights.machine_weight);
                if (!st.linear_metrics.empty()) {
                    weightDrag("Metric##w_met", st.req.weights.metric_weight);
                    if (st.req.objective_metric_id.empty()) {
                        st.req.objective_metric_id = st.linear_metrics.front().metric_id;
                    }
                    std::string mPrev = st.req.objective_metric_id;
                    for (const auto& lm : st.linear_metrics) {
                        if (lm.metric_id == st.req.objective_metric_id) {
                            mPrev = lm.label;
                            break;
                        }
                    }
                    ImGui::SameLine();
                    ImGui::SetNextItemWidth(-1.0f);
                    if (ImGui::BeginCombo("##w_met_id", mPrev.c_str())) {
                        for (const auto& lm : st.linear_metrics) {
                            const bool sel = (lm.metric_id == st.req.objective_metric_id);
                            if (ImGui::Selectable(lm.label.c_str(), sel) && !sel) {
                                st.req.objective_metric_id = lm.metric_id;
                                if (st.req.objective == GeneratorObjectiveKind::CustomWeighted) {
                                    markMutated();
                                }
                            }
                        }
                        ImGui::EndCombo();
                    }
                }
                weightDrag("Byproducts##w_byp", st.req.weights.byproduct_weight);

                const bool hasCostEditableInputs = std::any_of(
                    st.req.inputs.begin(), st.req.inputs.end(),
                    [&](const GeneratorInputSpec& inp) {
                        const bool isNatRaw = st.cached_index
                            ? st.cached_index->isNaturalRaw(inp.resource_id)
                            : inp.auto_added_raw;
                        return inp.enabled || !isNatRaw;
                    });
                if (hasCostEditableInputs && ImGui::TreeNode("Per-Input Cost Overrides###gen_inp_costs")) {
                    for (size_t ii = 0; ii < st.req.inputs.size(); ++ii) {
                        auto& inp = st.req.inputs[ii];
                        const bool isNatRaw = st.cached_index
                            ? st.cached_index->isNaturalRaw(inp.resource_id)
                            : inp.auto_added_raw;
                        if (!inp.enabled && isNatRaw) {
                            continue;
                        }
                        ImGui::PushID(static_cast<int>(ii));
                        bool hasCustom = inp.custom_cost_weight.has_value();
                        const std::string rName = getResourceDisplayName(pkg, inp.resource_id);
                        if (ImGui::Checkbox("##cw_en", &hasCustom)) {
                            if (hasCustom) inp.custom_cost_weight = 1.0;
                            else inp.custom_cost_weight.reset();
                            markMutated();
                        }
                        ImGui::SameLine(0.0f, 4.0f);
                        if (hasCustom && inp.custom_cost_weight.has_value()) {
                            float f = static_cast<float>(*inp.custom_cost_weight);
                            ImGui::SetNextItemWidth(76.0f);
                            ImGui::DragFloat(rName.c_str(), &f, 0.1f, 0.0f, 10000.0f, "%.3g");
                            if (ImGui::IsItemEdited()) {
                                *inp.custom_cost_weight = std::max(0.0, static_cast<double>(f));
                            }
                            if (ImGui::IsItemDeactivatedAfterEdit()) {
                                markMutated();
                            }
                        } else {
                            ImGui::TextDisabled("%s (auto)", rName.c_str());
                        }
                        ImGui::PopID();
                    }
                    ImGui::TreePop();
                }

                ImGui::TreePop();
            }
        }
        ImGui::EndChild();

        ImGui::Separator();

        // Bottom Generate / Cancel + Auto-Regen bar
        const bool busy = isGeneratorBusy();
        if (busy) {
            if (ImGui::Button("Cancel##gen_cancel_btn", ImVec2(96.0f, 0.0f))) {
                cancelGenerator();
            }
        } else {
            const bool canGen = hasValidGeneratorTargetsAndAnchors(st.req);
            ImGui::BeginDisabled(!canGen);
            ImGui::PushStyleColor(ImGuiCol_Button, pal.accent);
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, pal.accentHover);
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, pal.accentActive);
            ImGui::PushStyleColor(ImGuiCol_Text, ui_icons::contrastingTextColor(pal.accent));
            if (ImGui::Button("Generate##gen_run_btn", ImVec2(96.0f, 0.0f))) {
                triggerGeneratorRegenerate(/*synchronous=*/false);
            }
            ImGui::PopStyleColor(4);
            ImGui::EndDisabled();
            if (!canGen && !st.req.targets.empty() && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                ImGui::SetTooltip("Auto (co-product) targets require at least one Fixed target or a finite capped input.");
            }
        }
        ImGui::SameLine();
        if (ImGui::Checkbox("Auto-Regen##gen_auto_regen", &st.auto_regenerate)) {
            if (st.auto_regenerate && hasValidGeneratorTargetsAndAnchors(st.req) && !st.last_result.has_value()) {
                triggerGeneratorRegenerate(/*synchronous=*/false);
            }
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Automatically regenerate whenever targets, inputs, objective, or blacklists change.");
        }

        ImGui::EndChild();
    };

    // ------------------------------------------------------------------------
    // Right Pane: Preview Graph | Summary | Blacklist (N) + Placement Footer
    // ------------------------------------------------------------------------
    auto drawInfeasibilityView = [&](const GeneratorResult& res) {
        const auto& rep = res.infeasibility;
        if (ImGui::BeginChild("##gen_infeasible_scroll", ImVec2(0.0f, 0.0f), ImGuiChildFlags_Borders)) {
            const char* tierTitle = "No Feasible Production Plan";
            if (rep.tier == 1) tierTitle = "Unreachable Target (Tier 1 Structural)";
            else if (rep.tier == 2) tierTitle = "Insufficient Supply or Strict Policy (Tier 2)";
            else if (rep.tier == 3) tierTitle = "Constraint Conflict (Tier 3)";

            ImGui::Spacing();
            drawStatusPill(tierTitle, pal.statusError);
            if (rep.tier == 2 && rep.max_achievable_saturation > 1e-6 && rep.max_achievable_saturation < 1.0) {
                ImGui::SameLine();
                ScopedFont mf(mathFont);
                ImGui::TextColored(pal.statusWarning, "Max Achievable: %.1f%%",
                                   rep.max_achievable_saturation * 100.0);
                ImGui::ProgressBar(static_cast<float>(std::clamp(rep.max_achievable_saturation, 0.0, 1.0)),
                                   ImVec2(-1.0f, 14.0f));
            }
            ImGui::Spacing();

            if (rep.diagnostics.empty()) {
                ImGui::TextWrapped("%s", res.error_message.empty()
                    ? "The solver could not find a feasible production plan for the current constraints."
                    : res.error_message.c_str());
            } else {
                for (size_t di = 0; di < rep.diagnostics.size(); ++di) {
                    const auto& diag = rep.diagnostics[di];
                    ImGui::PushID(static_cast<int>(di));
                    ImGui::PushStyleColor(ImGuiCol_ChildBg, pal.frameBg);
                    const float cardH = 0.0f;
                    if (ImGui::BeginChild("##diag_card", ImVec2(-1.0f, cardH),
                                          ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY)) {
                        ImGui::TextColored(pal.statusWarning, "%s", diag.summary.c_str());
                        if (!diag.detail.empty()) {
                            ImGui::TextWrapped("%s", diag.detail.c_str());
                        }
                        if (!diag.fixes.empty()) {
                            ImGui::Spacing();
                            const float cardRightX = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;
                            for (size_t fi = 0; fi < diag.fixes.size(); ++fi) {
                                const auto& fix = diag.fixes[fi];
                                const float btnW = ImGui::CalcTextSize(fix.label.c_str()).x +
                                                   ImGui::GetStyle().FramePadding.x * 2.0f;
                                if (fi > 0) {
                                    const float nextX = ImGui::GetItemRectMax().x - ImGui::GetWindowPos().x + 6.0f;
                                    if (nextX + btnW <= cardRightX) {
                                        ImGui::SameLine(0.0f, 6.0f);
                                    }
                                }
                                ImGui::PushID(static_cast<int>(fi));
                                ImGui::PushStyleColor(ImGuiCol_Button, pal.accent);
                                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, pal.accentHover);
                                ImGui::PushStyleColor(ImGuiCol_Text, ui_icons::contrastingTextColor(pal.accent));
                                if (ImGui::SmallButton(fix.label.c_str())) {
                                    applyGeneratorFix(fix);
                                }
                                ImGui::PopStyleColor(3);
                                ImGui::PopID();
                            }
                        }
                    }
                    ImGui::EndChild();
                    ImGui::PopStyleColor();
                    ImGui::Spacing();
                    ImGui::PopID();
                }
            }
        }
        ImGui::EndChild();
    };

    auto drawPreviewCanvasTab = [&]() {
        // Inline Undo Toast Banner (G5)
        if (st.undo_banner.visible) {
            ImGui::PushStyleColor(ImGuiCol_ChildBg,
                ImVec4(pal.statusInfo.x, pal.statusInfo.y, pal.statusInfo.z, pal.isDark ? 0.20f : 0.14f));
            const float bannerH = frameH + 8.0f;
            if (ImGui::BeginChild("##gen_undo_banner", ImVec2(-1.0f, bannerH), ImGuiChildFlags_Borders,
                                  ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse)) {
                ImDrawList* dl = ImGui::GetWindowDrawList();
                const ImVec2 p = ImGui::GetCursorScreenPos();
                const float midY = p.y + (bannerH - 8.0f) * 0.5f;
                ui_icons::drawInfoCircle(dl, ImVec2(p.x + 8.0f, midY), 13.0f, toU32Alpha(pal.statusInfo));
                ImGui::Dummy(ImVec2(18.0f, 1.0f));
                ImGui::SameLine(0.0f, 4.0f);
                ImGui::AlignTextToFramePadding();
                const float undoW = ImGui::CalcTextSize("Undo").x + 14.0f;
                const float closeW = frameH;
                const float msgMaxW = std::max(40.0f, ImGui::GetContentRegionAvail().x - undoW - closeW - 14.0f);
                const std::string truncMsg = truncateForFontSize(uiFont, fontSize, st.undo_banner.message, msgMaxW);
                ImGui::TextUnformatted(truncMsg.c_str());
                if (truncMsg != st.undo_banner.message && ImGui::IsItemHovered()) {
                    ImGui::SetTooltip("%s", st.undo_banner.message.c_str());
                }
                ImGui::SameLine();
                const float rem = ImGui::GetContentRegionAvail().x;
                if (rem > undoW + closeW + 8.0f) {
                    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + rem - undoW - closeW - 8.0f);
                }
                if (ImGui::SmallButton("Undo##gen_banner_undo")) {
                    clickGeneratorUndoBanner();
                }
                ImGui::SameLine(0.0f, 4.0f);
                if (ui_icons::closeIconButton("##gen_banner_close", frameH, toU32Alpha(pal.textMuted))) {
                    st.undo_banner.visible = false;
                }
            }
            ImGui::EndChild();
            ImGui::PopStyleColor();
        }

        const bool busy = isGeneratorBusy();
        if (!st.last_result.has_value()) {
            if (ImGui::BeginChild("##gen_empty_preview", ImVec2(0.0f, 0.0f), ImGuiChildFlags_Borders)) {
                const ImVec2 avail = ImGui::GetContentRegionAvail();
                const char* msg = busy
                    ? "Generating production line..."
                    : "Add one or more Desired Outputs to generate a production line.";
                ImGui::SetCursorPosY(std::max(16.0f, avail.y * 0.34f));
                if (busy) {
                    const ImVec2 tSz = ImGui::CalcTextSize(msg);
                    ImGui::SetCursorPosX(std::max(28.0f, (avail.x - tSz.x) * 0.5f));
                    const ImVec2 spPos = ImGui::GetCursorScreenPos();
                    const float angle = static_cast<float>(std::fmod(ImGui::GetTime() * 4.5, 6.283185307179586));
                    ui_icons::drawSpinner(ImGui::GetWindowDrawList(),
                                          ImVec2(spPos.x - 14.0f, spPos.y + tSz.y * 0.5f),
                                          7.0f, toU32Alpha(pal.accent), angle, 1.8f);
                    ImGui::TextDisabled("%s", msg);
                } else {
                    ImGui::PushStyleColor(ImGuiCol_Text, pal.textMuted);
                    ImGui::TextWrapped("%s", msg);
                    ImGui::PopStyleColor();
                    if (st.req.targets.empty()) {
                        ImGui::Spacing();
                        const float bW = std::min(180.0f, std::max(120.0f, avail.x - 16.0f));
                        ImGui::SetCursorPosX(std::max(8.0f, (avail.x - bW) * 0.5f));
                        if (ImGui::Button("+ Add Desired Output##gen_empty_add", ImVec2(bW, 0.0f))) {
                            st.res_picker_for_target = true;
                            st.res_picker_search[0] = '\0';
                            st.res_picker_highlight = 0;
                            st.res_picker_focus_search = true;
                            st.open_res_picker_popup = true;
                        }
                    }
                }
            }
            ImGui::EndChild();
            return;
        }

        const GeneratorResult& res = *st.last_result;
        if (res.status == GeneratorStatus::Infeasible) {
            drawInfeasibilityView(res);
            return;
        }
        if (res.status != GeneratorStatus::Success || !res.preview_graph || !res.preview_solver) {
            if (ImGui::BeginChild("##gen_err_preview", ImVec2(0.0f, 0.0f), ImGuiChildFlags_Borders)) {
                ImGui::Spacing();
                ImGui::TextColored(pal.statusError, "%s",
                                   res.error_message.empty() ? "Generation failed." : res.error_message.c_str());
            }
            ImGui::EndChild();
            return;
        }

        // Rebuild cached preview layout & wire geometry only when result/density/style/unit changes
        st.rebuildPreviewRenderCacheIfNeeded(settings.nodeDensity, settings.linkStyle);
        const FactoryGraph& pGraph = *res.preview_graph;
        const FactorySolver& pSolver = *res.preview_solver;

        if (!ImGui::BeginChild("##gen_preview_canvas", ImVec2(0.0f, 0.0f), ImGuiChildFlags_Borders,
                               ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse)) {
            ImGui::EndChild();
            return;
        }

        const ImVec2 canvasMin = ImGui::GetCursorScreenPos();
        const ImVec2 canvasAvail = ImGui::GetContentRegionAvail();
        const ImVec2 canvasSize(std::max(40.0f, canvasAvail.x), std::max(40.0f, canvasAvail.y));
        const ImVec2 canvasMax = canvasMin + canvasSize;

        // Auto-fit preview camera when requested
        if (st.preview_fit_requested && st.preview_has_bounds) {
            const float bw = std::max(40.0f, st.preview_content_bounds.width() + kPreviewFitPadding * 2.0f);
            const float bh = std::max(40.0f, st.preview_content_bounds.height() + kPreviewFitPadding * 2.0f);
            st.preview_zoom = std::clamp(std::min(canvasSize.x / bw, canvasSize.y / bh),
                                         kPreviewMinZoom, kPreviewFitMaxZoom);
            const Vec2 contentCenter = st.preview_content_bounds.center();
            st.preview_pan = Vec2{
                contentCenter.x - (canvasSize.x * 0.5f) / st.preview_zoom,
                contentCenter.y - (canvasSize.y * 0.5f) / st.preview_zoom
            };
            st.preview_fit_requested = false;
        }

        ImGui::InvisibleButton("##gen_preview_hit", canvasSize,
                               ImGuiButtonFlags_MouseButtonLeft |
                               ImGuiButtonFlags_MouseButtonRight |
                               ImGuiButtonFlags_MouseButtonMiddle);
        const bool hovered = ImGui::IsItemHovered();
        const bool active = ImGui::IsItemActive();
        const ImGuiIO& io = ImGui::GetIO();

        auto worldToScreen = [&](Vec2 w) -> ImVec2 {
            return ImVec2(canvasMin.x + (w.x - st.preview_pan.x) * st.preview_zoom,
                          canvasMin.y + (w.y - st.preview_pan.y) * st.preview_zoom);
        };
        auto screenToWorld = [&](ImVec2 s) -> Vec2 {
            return Vec2{
                (s.x - canvasMin.x) / st.preview_zoom + st.preview_pan.x,
                (s.y - canvasMin.y) / st.preview_zoom + st.preview_pan.y
            };
        };

        // Zoom around cursor via mouse wheel
        if (hovered && std::abs(io.MouseWheel) > 1e-4f) {
            const Vec2 before = screenToWorld(io.MousePos);
            const float factor = std::pow(1.12f, io.MouseWheel);
            st.preview_zoom = std::clamp(st.preview_zoom * factor, kPreviewMinZoom, kPreviewMaxZoom);
            const Vec2 after = screenToWorld(io.MousePos);
            st.preview_pan = st.preview_pan + (before - after);
        }

        // Pan via MMB or RMB drag
        if (active && (ImGui::IsMouseDragging(ImGuiMouseButton_Middle, 1.0f) ||
                       ImGui::IsMouseDragging(ImGuiMouseButton_Right, 3.0f))) {
            if (ImGui::IsMouseDragging(ImGuiMouseButton_Right, 3.0f)) {
                st.preview_rmb_dragged = true;
            }
            st.preview_pan.x -= io.MouseDelta.x / st.preview_zoom;
            st.preview_pan.y -= io.MouseDelta.y / st.preview_zoom;
        }
        if (!ImGui::IsMouseDown(ImGuiMouseButton_Right)) {
            // Reset RMB drag tracker on release (checked after click test below)
        }

        const Vec2 mouseWorld = screenToWorld(io.MousePos);
        const Vec2 visWorldMin = screenToWorld(canvasMin);
        const Vec2 visWorldMax = screenToWorld(canvasMax);

        // Hit-test hovered node first (top-most wins)
        uint64_t hoveredNodeId = static_cast<uint64_t>(-1);
        if (hovered) {
            for (auto it = st.preview_nodes.rbegin(); it != st.preview_nodes.rend(); ++it) {
                const Node* n = pGraph.getNode(it->node_id);
                if (!n) continue;
                const Vec2 pos = n->position.isFinite() ? n->position : Vec2{0.0f, 0.0f};
                if (mouseWorld.x >= pos.x && mouseWorld.x <= pos.x + it->layout.size.x &&
                    mouseWorld.y >= pos.y && mouseWorld.y <= pos.y + it->layout.size.y) {
                    hoveredNodeId = n->id;
                    break;
                }
            }
        }

        // Allow LMB drag on empty background to pan cleanly
        if (active && hoveredNodeId == static_cast<uint64_t>(-1) &&
            ImGui::IsMouseDragging(ImGuiMouseButton_Left, 4.0f)) {
            st.preview_lmb_panning = true;
        }
        if (st.preview_lmb_panning && ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
            st.preview_pan.x -= io.MouseDelta.x / st.preview_zoom;
            st.preview_pan.y -= io.MouseDelta.y / st.preview_zoom;
        } else if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
            st.preview_lmb_panning = false;
        }

        // Hit-test hovered wire when not over a node
        uint64_t hoveredConnId = static_cast<uint64_t>(-1);
        if (hovered && hoveredNodeId == static_cast<uint64_t>(-1)) {
            const float maxDist = 8.0f / st.preview_zoom;
            float bestDist = maxDist;
            for (const auto& pw : st.preview_wires) {
                const auto hit = wire_geom::hitTestWirePathPoint(pw.path, mouseWorld, bestDist);
                if (hit.hit && hit.distance < bestDist) {
                    bestDist = hit.distance;
                    hoveredConnId = pw.conn_id;
                }
            }
        }

        // Render preview canvas with ImDrawList
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->PushClipRect(canvasMin, canvasMax, true);

        // Background + subtle preview grid
        dl->AddRectFilled(canvasMin, canvasMax, toU32Alpha(pal.canvasBg));
        {
            const float gridStep = 32.0f * st.preview_zoom;
            if (gridStep >= 10.0f) {
                const ImU32 gCol = toU32Alpha(pal.gridLine, 0.55f);
                const float offX = std::fmod(-st.preview_pan.x * st.preview_zoom, gridStep);
                const float offY = std::fmod(-st.preview_pan.y * st.preview_zoom, gridStep);
                for (float gx = canvasMin.x + (offX < 0 ? offX + gridStep : offX); gx < canvasMax.x; gx += gridStep) {
                    dl->AddLine(ImVec2(gx, canvasMin.y), ImVec2(gx, canvasMax.y), gCol, 1.0f);
                }
                for (float gy = canvasMin.y + (offY < 0 ? offY + gridStep : offY); gy < canvasMax.y; gy += gridStep) {
                    dl->AddLine(ImVec2(canvasMin.x, gy), ImVec2(canvasMax.x, gy), gCol, 1.0f);
                }
            }
        }

        const float z = st.preview_zoom;
        const float scaledUiFont = std::max(6.0f, 13.0f * z);
        const float scaledMathFont = std::max(6.0f, 13.0f * z);
        const float scaledMicroFont = std::max(6.0f, 10.5f * z);
        const float scaledPillFont = std::max(6.0f, 11.5f * z);

        // 1. Draw wires
        std::vector<ImVec2> screenPoly;
        for (const auto& pw : st.preview_wires) {
            if (pw.path.bounds.max.x < visWorldMin.x - 40.0f || pw.path.bounds.min.x > visWorldMax.x + 40.0f ||
                pw.path.bounds.max.y < visWorldMin.y - 40.0f || pw.path.bounds.min.y > visWorldMax.y + 40.0f) {
                continue;
            }
            const bool isHovWire = (pw.conn_id == hoveredConnId);
            ImVec4 wCol = pal.isDark ? ImVec4(0.84f, 0.85f, 0.88f, 0.88f) : ImVec4(0.20f, 0.22f, 0.26f, 0.88f);
            if (isHovWire) wCol = pal.linkHoverBorder;
            else if (pw.state == WireState::INVALID) wCol = pal.statusError;
            else if (pw.state == WireState::INACTIVE) wCol.w = 0.40f;

            const float thick = std::max(1.0f, (isHovWire ? 2.4f : 1.5f) * std::min(1.3f, z));
            const ImU32 wColU32 = toU32Alpha(wCol);

            if (pw.path.style == LinkStyle::Bezier && !pw.path.bezierSegments.empty()) {
                for (const auto& seg : pw.path.bezierSegments) {
                    dl->AddBezierCubic(
                        worldToScreen(seg.p0), worldToScreen(seg.p1),
                        worldToScreen(seg.p2), worldToScreen(seg.p3),
                        wColU32, thick);
                }
            } else if (pw.path.polyline.size() >= 2) {
                screenPoly.clear();
                screenPoly.reserve(pw.path.polyline.size());
                for (const Vec2& p : pw.path.polyline) {
                    screenPoly.push_back(worldToScreen(p));
                }
                dl->AddPolyline(screenPoly.data(), static_cast<int>(screenPoly.size()), wColU32, 0, thick);
            }
        }

        // 2. Draw wire flow pills (when zoom >= 0.45)
        if (z >= 0.45f) {
            for (const auto& pw : st.preview_wires) {
                if (!pw.label_anchor.visible || pw.label_text.empty()) continue;
                const ImVec2 scPos = worldToScreen(pw.label_anchor.position);
                if (scPos.x < canvasMin.x - 60.0f || scPos.x > canvasMax.x + 60.0f ||
                    scPos.y < canvasMin.y - 30.0f || scPos.y > canvasMax.y + 30.0f) {
                    continue;
                }
                const ImVec2 tSz = calcFontTextSize(mathFont, scaledPillFont, pw.label_text);
                const float px = 4.0f * z;
                const float py = 2.0f * z;
                const ImVec2 pMin(scPos.x - tSz.x * 0.5f - px, scPos.y - tSz.y * 0.5f - py);
                const ImVec2 pMax(scPos.x + tSz.x * 0.5f + px, scPos.y + tSz.y * 0.5f + py);
                const bool isHovWire = (pw.conn_id == hoveredConnId);
                dl->AddRectFilled(pMin, pMax, toU32Alpha(isHovWire ? pal.linkLabelHoverBg : pal.linkLabelBg), 3.0f * z);
                dl->AddRect(pMin, pMax, toU32Alpha(isHovWire ? pal.linkLabelHoverBorder : pal.linkLabelBorder), 3.0f * z, 0, 1.0f);
                dl->AddText(mathFont, scaledPillFont, ImVec2(pMin.x + px, pMin.y + py),
                            toU32Alpha(pal.linkLabelText), pw.label_text.c_str());
            }
        }

        // 3. Draw nodes
        auto accentColorFor = [&](PinStatusAccent acc) -> ImVec4 {
            switch (acc) {
                case PinStatusAccent::UnconnectedInput:  return pal.pinUnconnectedInput;
                case PinStatusAccent::UnconnectedOutput: return pal.pinUnconnectedOutput;
                case PinStatusAccent::TerminalSource:    return pal.terminalSourceAccent;
                case PinStatusAccent::TerminalSink:      return pal.terminalSinkAccent;
                case PinStatusAccent::Excess:            return pal.pinExcess;
                case PinStatusAccent::Bottlenecked:      return pal.statusBottleneck;
                case PinStatusAccent::InvalidFormula:    return pal.statusError;
                case PinStatusAccent::None:
                default:                                 return pal.pinWiredNeutral;
            }
        };

        for (const auto& pn : st.preview_nodes) {
            const Node* node = pGraph.getNode(pn.node_id);
            if (!node) continue;
            const Vec2 origin = node->position.isFinite() ? node->position : Vec2{0.0f, 0.0f};
            if (origin.x + pn.layout.size.x < visWorldMin.x - 20.0f || origin.x > visWorldMax.x + 20.0f ||
                origin.y + pn.layout.size.y < visWorldMin.y - 20.0f || origin.y > visWorldMax.y + 20.0f) {
                continue;
            }

            const bool isHov = (node->id == hoveredNodeId);
            const ImVec2 nMin = worldToScreen(origin);
            const ImVec2 nMax = worldToScreen(origin + pn.layout.size);
            const float rounding = 5.0f * z;

            auto drawPreviewPin = [&](const GeneratorPanelState::PreviewPinCache& ppc, bool isInput) {
                const Port* port = pGraph.getPort(ppc.port_id);
                if (!port) return;
                const Resource* res = pkg.findResource(port->resource_key);
                const bool isConn = !pGraph.getConnectionsForPort(port->id).empty();
                const PinVisualState vis = resolvePinVisualState(
                    isInput, isConn, port->user_constraint, port->constraint_mode,
                    pSolver.getResolvedConstraintMode(port->id),
                    port->excess_rate, pSolver.getGoalSaturation(port->id),
                    pSolver.isGoalBottlenecked(port->id), pSolver.isPortBindingCap(port->id),
                    !port->constraint_expr_error.empty());

                const ImVec2 sockScreen = worldToScreen(origin + ppc.geom.socketCenter);
                const ImVec4 accCol = accentColorFor(vis.accent);
                const ImU32 bgFill = toU32Alpha(pn.layout.isTerminal
                    ? (pn.layout.isTerminalSource ? pal.terminalSourceBg : pal.terminalSinkBg)
                    : pal.nodeBg);
                ui_icons::drawPinSocket(dl, sockScreen, std::max(2.0f, NodeLayoutMetrics::kPinSocketRadius * z),
                                        vis.socket_shape, toU32Alpha(accCol), bgFill, std::max(1.0f, 1.5f * z));

                if (z >= 0.25f) {
                    const ImVec2 ifMin = worldToScreen(origin + ppc.geom.iconFrameRect.min);
                    const ImVec2 ifMax = worldToScreen(origin + ppc.geom.iconFrameRect.max);
                    if (vis.accent != PinStatusAccent::None) {
                        const ImVec2 acMin = worldToScreen(origin + ppc.geom.accentRect.min);
                        const ImVec2 acMax = worldToScreen(origin + ppc.geom.accentRect.max);
                        dl->AddRectFilled(acMin, acMax, toU32Alpha(accCol), 1.0f * z);
                    }
                    dl->AddRect(ifMin, ifMax, toU32Alpha(vis.accent != PinStatusAccent::None ? accCol : pal.pinIconFrameNeutral, 0.80f),
                                2.0f * z, 0, 1.0f);
                    if (res) {
                        ImTextureID tex = IconCache::instance().getResourceIcon(m_iconPackageId, *res);
                        dl->AddImage(tex,
                                     worldToScreen(origin + ppc.geom.iconInnerRect.min),
                                     worldToScreen(origin + ppc.geom.iconInnerRect.max));
                    }
                    if (vis.constraint_glyph != ConstraintGlyphKind::None) {
                        const ImVec2 gPos = worldToScreen(origin + ppc.geom.glyphCenter);
                        ImVec4 gCol = pal.glyphLimit;
                        if (vis.constraint_glyph == ConstraintGlyphKind::Target) gCol = pal.glyphTarget;
                        else if (vis.constraint_glyph == ConstraintGlyphKind::Push) gCol = pal.glyphPush;
                        else if (vis.constraint_glyph == ConstraintGlyphKind::Error) gCol = pal.statusError;
                        ui_icons::drawConstraintGlyph(dl, gPos, NodeLayoutMetrics::kPinGlyphSize * z,
                                                      vis.constraint_glyph, toU32Alpha(gCol),
                                                      vis.is_bottlenecked, toU32Alpha(pal.statusBottleneck));
                    }
                    if (pn.layout.showResourceNames && !pn.layout.isTerminal && res && z >= 0.45f) {
                        const float maxLblW = ppc.geom.labelRect.width() * z;
                        const std::string lbl = truncateForFontSize(uiFont, scaledUiFont, res->name, maxLblW);
                        const ImVec2 lSz = calcFontTextSize(uiFont, scaledUiFont, lbl);
                        const ImVec2 lMin = worldToScreen(origin + ppc.geom.labelRect.min);
                        const ImVec2 lMax = worldToScreen(origin + ppc.geom.labelRect.max);
                        const float lx = isInput ? lMin.x : (lMax.x - lSz.x);
                        dl->AddText(uiFont, scaledUiFont, ImVec2(lx, (lMin.y + lMax.y - lSz.y) * 0.5f),
                                    toU32Alpha(pal.textPrimary), lbl.c_str());
                    }
                }

                // Floating outside pin pill (unconnected or +excess)
                if (z >= 0.45f && vis.show_outside_label) {
                    std::string pillText;
                    ImVec4 pillAccent = isInput ? pal.pinUnconnectedInput : pal.pinUnconnectedOutput;
                    if (isConn && vis.has_excess) {
                        pillText = "+" + formatResourceValueWithUnit(pGraph, port->resource_key, port->excess_rate);
                        pillAccent = pal.pinExcess;
                    } else {
                        pillText = formatResourceValueWithUnit(pGraph, port->resource_key, port->rate);
                    }
                    const ImVec2 tSz = calcFontTextSize(mathFont, scaledPillFont, pillText);
                    const float padX = 4.0f * z;
                    const float pillW = tSz.x + padX * 2.0f;
                    const float pillH = tSz.y + 4.0f * z;
                    const float px = isInput ? (sockScreen.x - 7.0f * z - pillW) : (sockScreen.x + 7.0f * z);
                    const float py = sockScreen.y - pillH * 0.5f;
                    dl->AddRectFilled(ImVec2(px, py), ImVec2(px + pillW, py + pillH),
                                      toU32Alpha(pal.linkLabelBg), 3.0f * z);
                    dl->AddRect(ImVec2(px, py), ImVec2(px + pillW, py + pillH),
                                toU32Alpha(pillAccent, 0.85f), 3.0f * z, 0, 1.0f);
                    dl->AddText(mathFont, scaledPillFont, ImVec2(px + padX, py + 2.0f * z),
                                toU32Alpha(pillAccent), pillText.c_str());
                }
            };

            if (pn.layout.isTerminal) {
                const ImVec4 termBg = pn.layout.isTerminalSource ? pal.terminalSourceBg : pal.terminalSinkBg;
                const ImVec4 termAcc = pn.layout.isTerminalSource ? pal.terminalSourceAccent : pal.terminalSinkAccent;
                dl->AddRectFilled(nMin, nMax, toU32Alpha(termBg), rounding);
                dl->AddRect(nMin, nMax, toU32Alpha(isHov ? pal.nodeHoverBorder : termAcc),
                            rounding, 0, isHov ? 2.0f : 1.3f);

                if (z >= 0.25f) {
                    const ImVec2 dirC = worldToScreen(origin + pn.layout.terminalDirGlyphRect.center());
                    ui_icons::drawTerminalDirectionGlyph(
                        dl, dirC, pn.layout.terminalDirGlyphRect.height() * 0.9f * z,
                        pn.layout.isTerminalSource, toU32Alpha(termAcc), std::max(1.0f, 1.5f * z));
                }
                if (pn.layout.showResourceNames && z >= 0.40f && pn.layout.terminalLabelRect.width() > 6.0f) {
                    const std::string resLbl = getResourceDisplayName(pkg, node->virtual_resource_key);
                    const std::string trunc = truncateForFontSize(
                        uiFont, scaledUiFont, resLbl, pn.layout.terminalLabelRect.width() * z);
                    const ImVec2 tSz = calcFontTextSize(uiFont, scaledUiFont, trunc);
                    const ImVec2 lMin = worldToScreen(origin + pn.layout.terminalLabelRect.min);
                    const ImVec2 lMax = worldToScreen(origin + pn.layout.terminalLabelRect.max);
                    const float tx = pn.layout.isTerminalSource ? lMin.x : (lMax.x - tSz.x);
                    dl->AddText(uiFont, scaledUiFont, ImVec2(tx, (lMin.y + lMax.y - tSz.y) * 0.5f),
                                toU32Alpha(pal.textPrimary), trunc.c_str());
                }
                for (const auto& ppc : pn.in_pins) drawPreviewPin(ppc, true);
                for (const auto& ppc : pn.out_pins) drawPreviewPin(ppc, false);
            } else {
                dl->AddRectFilled(nMin, nMax, toU32Alpha(pal.nodeBg), rounding);
                if (pn.layout.showHeader && z >= 0.25f) {
                    const ImVec2 hMin = worldToScreen(origin + pn.layout.headerRect.min);
                    const ImVec2 hMax = worldToScreen(origin + pn.layout.headerRect.max);
                    dl->AddRectFilled(hMin, hMax, toU32Alpha(pal.nodeHeaderBg), rounding, ImDrawFlags_RoundCornersTop);
                    dl->AddLine(ImVec2(hMin.x, hMax.y), hMax, toU32Alpha(pal.border), 1.0f);
                    if (z >= 0.35f) {
                        const std::string title = truncateForFontSize(
                            uiFont, scaledUiFont * 0.92f, node->name, std::max(16.0f, (hMax.x - hMin.x) - 10.0f * z));
                        const ImVec2 tSz = calcFontTextSize(uiFont, scaledUiFont * 0.92f, title);
                        dl->AddText(uiFont, scaledUiFont * 0.92f,
                                    ImVec2(hMin.x + 5.0f * z, (hMin.y + hMax.y - tSz.y) * 0.5f),
                                    toU32Alpha(pal.textPrimary), title.c_str());
                    }
                }
                dl->AddRect(nMin, nMax, toU32Alpha(isHov ? pal.nodeHoverBorder : pal.nodeBorder),
                            rounding, 0, isHov ? 2.0f : 1.1f);

                // Machine icon + corner icon_badge(s) + count + subtitle
                if (z >= 0.20f) {
                    if (const Machine* mach = pkg.findMachine(node->machine_key)) {
                        const ImVec2 machMin = worldToScreen(origin + pn.layout.machineIconRect.min);
                        const ImVec2 machMax = worldToScreen(origin + pn.layout.machineIconRect.max);
                        ImTextureID mTex = (pn.has_resolved_icon && !pn.resolved_icon.icon_id.empty() &&
                                            pn.resolved_icon.icon_id != mach->id)
                            ? IconCache::instance().getMachineIcon(m_iconPackageId, *mach, pn.resolved_icon.icon_id)
                            : IconCache::instance().getMachineIcon(m_iconPackageId, *mach);
                        dl->AddImage(mTex, machMin, machMax);

                        // Corner icon_badge(s) (e.g. auto-selected voltage tier pills)
                        if (z >= 0.30f && pn.has_resolved_icon && !pn.resolved_icon.badges.empty()) {
                            auto anchorCorner = [&](gamedata::IconBadgePosition pos, float bw, float bh) -> ImVec2 {
                                const float pad = 2.0f * z;
                                switch (pos) {
                                    case gamedata::IconBadgePosition::TopLeft:
                                        return ImVec2(machMin.x - pad, machMin.y - pad);
                                    case gamedata::IconBadgePosition::TopRight:
                                        return ImVec2(machMax.x - bw + pad, machMin.y - pad);
                                    case gamedata::IconBadgePosition::BottomLeft:
                                        return ImVec2(machMin.x - pad, machMax.y - bh + pad);
                                    case gamedata::IconBadgePosition::BottomRight:
                                    default:
                                        return ImVec2(machMax.x - bw + pad, machMax.y - bh + pad);
                                }
                            };
                            const ImU32 cardFillU32 = toU32Alpha(pal.nodeBg);
                            for (const auto& b : pn.resolved_icon.badges) {
                                const ImTextureID badgeTex = (!b.option_set.empty() && !b.option_key.empty())
                                    ? IconCache::instance().getOptionIconIfReady(
                                          m_iconPackageId, b.option_set, b.option_key)
                                    : 0;
                                if (badgeTex != 0) {
                                    const float bSz = std::max(8.0f, 15.0f * z);
                                    const ImVec2 bMin = anchorCorner(b.position, bSz, bSz);
                                    dl->AddImage(badgeTex, bMin, ImVec2(bMin.x + bSz, bMin.y + bSz));
                                } else if (!b.icon_only && !b.label.empty()) {
                                    const float badgeFont = std::max(6.5f, 10.5f * z);
                                    const ImVec2 tSz = calcFontTextSize(uiFont, badgeFont, b.label);
                                    const float bw = std::min(38.0f * z, tSz.x + 6.0f * z);
                                    const float bh = std::max(9.0f, 14.0f * z);
                                    const ImVec2 bMin = anchorCorner(b.position, bw, bh);
                                    const ImVec2 bMax(bMin.x + bw, bMin.y + bh);
                                    ImVec4 bgCol = pal.accent;
                                    if (!b.color.empty()) {
                                        ui_icons::parseHexColor(b.color, bgCol);
                                    }
                                    const ImVec4 fgCol = ui_icons::contrastingTextColor(bgCol);
                                    dl->AddRectFilled(bMin, bMax, toU32Alpha(bgCol), 2.5f * z);
                                    dl->AddRect(bMin, bMax, cardFillU32, 2.5f * z, 0, 1.0f);
                                    const std::string bLbl = truncateForFontSize(uiFont, badgeFont, b.label, std::max(4.0f, bw - 3.0f * z));
                                    const ImVec2 btSz = calcFontTextSize(uiFont, badgeFont, bLbl);
                                    dl->AddText(uiFont, badgeFont,
                                                ImVec2(bMin.x + (bw - btSz.x) * 0.5f, bMin.y + (bh - btSz.y) * 0.5f),
                                                toU32Alpha(fgCol), bLbl.c_str());
                                }
                            }
                        }
                    }
                }
                if (z >= 0.35f) {
                    const std::string cntStr = numfmt::formatNumber(node->machine_count, pGraph.getDisplayPrecision());
                    const ImVec2 cSz = calcFontTextSize(mathFont, scaledMathFont, cntStr);
                    const ImVec2 cMin = worldToScreen(origin + pn.layout.machineCountRect.min);
                    const ImVec2 cMax = worldToScreen(origin + pn.layout.machineCountRect.max);
                    dl->AddText(mathFont, scaledMathFont,
                                ImVec2((cMin.x + cMax.x - cSz.x) * 0.5f, (cMin.y + cMax.y - cSz.y) * 0.5f),
                                toU32Alpha(pal.textPrimary), cntStr.c_str());

                    if (pn.layout.showMachineSubtitle) {
                        if (const Machine* mach = pkg.findMachine(node->machine_key)) {
                            const ImVec2 sMin = worldToScreen(origin + pn.layout.machineSubtitleRect.min);
                            const ImVec2 sMax = worldToScreen(origin + pn.layout.machineSubtitleRect.max);
                            const std::string sub = truncateForFontSize(
                                uiFont, scaledMicroFont, mach->name, std::max(16.0f, sMax.x - sMin.x));
                            const ImVec2 sSz = calcFontTextSize(uiFont, scaledMicroFont, sub);
                            dl->AddText(uiFont, scaledMicroFont,
                                        ImVec2((sMin.x + sMax.x - sSz.x) * 0.5f, (sMin.y + sMax.y - sSz.y) * 0.5f),
                                        toU32Alpha(pal.textMuted), sub.c_str());
                        }
                    }
                }

                for (const auto& ppc : pn.in_pins) drawPreviewPin(ppc, true);
                for (const auto& ppc : pn.out_pins) drawPreviewPin(ppc, false);
            }
        }

        // Bottom-right clickable Zoom % pill (click to Fit)
        ImVec2 zoomPillMin{};
        ImVec2 zoomPillMax{};
        bool hoveredZoomPill = false;
        {
            char zBuf[24];
            std::snprintf(zBuf, sizeof(zBuf), "%d%%", static_cast<int>(std::lround(st.preview_zoom * 100.0f)));
            const float zFontSz = std::max(10.0f, fontSize * 0.82f);
            const ImVec2 zSz = calcFontTextSize(mathFont, zFontSz, zBuf);
            zoomPillMax = ImVec2(canvasMax.x - 8.0f, canvasMax.y - 6.0f);
            zoomPillMin = ImVec2(zoomPillMax.x - zSz.x - 10.0f, zoomPillMax.y - zSz.y - 4.0f);
            hoveredZoomPill = hovered &&
                              io.MousePos.x >= zoomPillMin.x && io.MousePos.x <= zoomPillMax.x &&
                              io.MousePos.y >= zoomPillMin.y && io.MousePos.y <= zoomPillMax.y;
            dl->AddRectFilled(zoomPillMin, zoomPillMax,
                              toU32Alpha(hoveredZoomPill ? pal.frameBg : pal.panelBg, 0.86f), 3.0f);
            dl->AddRect(zoomPillMin, zoomPillMax,
                        toU32Alpha(hoveredZoomPill ? pal.accent : pal.border, 0.8f), 3.0f, 0, 1.0f);
            dl->AddText(mathFont, zFontSz,
                        ImVec2(zoomPillMin.x + 5.0f, zoomPillMin.y + 2.0f),
                        toU32Alpha(hoveredZoomPill ? pal.textPrimary : pal.textMuted), zBuf);
        }

        // Bottom-left hint bar (kept clear of zoom pill)
        {
            const float hintFontSz = std::max(10.0f, fontSize * 0.82f);
            const float hintMaxW = std::max(40.0f, (zoomPillMin.x - canvasMin.x) - 20.0f);
            const char* fullHint =
                "Pan: Drag · Zoom: Wheel · Dbl-Click: Fit · Click node: Actions · Shift+Click: Blacklist";
            const char* shortHint = "Drag: Pan · Wheel: Zoom · Click: Node · Shift+Click: Blacklist";
            const char* hint = (calcFontTextSize(uiFont, hintFontSz, fullHint).x <= hintMaxW)
                ? fullHint
                : shortHint;
            const std::string truncHint = truncateForFontSize(uiFont, hintFontSz, hint, hintMaxW);
            const ImVec2 hSz = calcFontTextSize(uiFont, hintFontSz, truncHint);
            const ImVec2 hPos(canvasMin.x + 8.0f, canvasMax.y - hSz.y - 6.0f);
            dl->AddRectFilled(ImVec2(hPos.x - 4.0f, hPos.y - 2.0f),
                              ImVec2(hPos.x + hSz.x + 4.0f, hPos.y + hSz.y + 2.0f),
                              toU32Alpha(pal.panelBg, 0.78f), 3.0f);
            dl->AddText(uiFont, hintFontSz, hPos, toU32Alpha(pal.textMuted), truncHint.c_str());
        }

        // Non-blocking busy spinner pill when regenerating over existing preview
        if (busy) {
            const char* spText = "Regenerating...";
            const ImVec2 tSz = ImGui::CalcTextSize(spText);
            const float pW = tSz.x + 34.0f;
            const float pH = tSz.y + 10.0f;
            const ImVec2 pMin(canvasMax.x - pW - 10.0f, canvasMin.y + 8.0f);
            const ImVec2 pMax(pMin.x + pW, pMin.y + pH);
            dl->AddRectFilled(pMin, pMax, toU32Alpha(pal.panelBg, 0.92f), 4.0f);
            dl->AddRect(pMin, pMax, toU32Alpha(pal.accent), 4.0f, 0, 1.2f);
            const float angle = static_cast<float>(std::fmod(ImGui::GetTime() * 4.5, 6.283185307179586));
            ui_icons::drawSpinner(dl, ImVec2(pMin.x + 14.0f, (pMin.y + pMax.y) * 0.5f),
                                  6.0f, toU32Alpha(pal.accent), angle, 1.6f);
            dl->AddText(ImVec2(pMin.x + 26.0f, pMin.y + 5.0f), toU32Alpha(pal.textPrimary), spText);
        }

        dl->PopClipRect();

        // Direct node click / Shift+Click handling (G5, §2.6)
        const bool cleanLmbClick = hovered && ImGui::IsMouseReleased(ImGuiMouseButton_Left) &&
                                   !ImGui::IsMouseDragging(ImGuiMouseButton_Left, 4.0f) && !st.preview_lmb_panning;
        const bool cleanRmbClick = hovered && ImGui::IsMouseReleased(ImGuiMouseButton_Right) &&
                                   !st.preview_rmb_dragged;
        if (!ImGui::IsMouseDown(ImGuiMouseButton_Right)) {
            st.preview_rmb_dragged = false;
        }

        if (cleanLmbClick && hoveredZoomPill) {
            st.preview_fit_requested = true;
        } else if (hovered && hoveredNodeId == static_cast<uint64_t>(-1) &&
                   ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
            st.preview_fit_requested = true;
        } else if ((cleanLmbClick || cleanRmbClick) && hoveredNodeId != static_cast<uint64_t>(-1)) {
            if (const Node* clickedNode = pGraph.getNode(hoveredNodeId)) {
                if (cleanLmbClick && io.KeyShift && !clickedNode->isVirtualTerminal()) {
                    // Shift+Click: instant 1-click Disable Recipe!
                    const Recipe* rec = pkg.findRecipe(clickedNode->selected_recipe_key);
                    const std::string rLabel = (rec && !rec->name.empty()) ? rec->name : clickedNode->selected_recipe_key;
                    blacklistFromGenerator(GeneratorBlacklistKind::Recipe, clickedNode->selected_recipe_key, rLabel);
                } else if (!clickedNode->isVirtualTerminal() || clickedNode->kind == NodeKind::ResourceSource) {
                    st.clicked_preview_node_id = hoveredNodeId;
                    st.open_preview_node_popover = true;
                    st.show_alternates_browser = false;
                    st.popover_cap_math_session.clear();
                }
            }
        }

        // Hover tooltips for preview nodes, wires & zoom pill
        if (hovered && !ImGui::IsPopupOpen("##gen_preview_node_popover")) {
            if (hoveredZoomPill) {
                ImGui::SetTooltip("Preview zoom: %d%%\nClick to fit preview graph to view.",
                                  static_cast<int>(std::lround(st.preview_zoom * 100.0f)));
            } else if (hoveredNodeId != static_cast<uint64_t>(-1)) {
                if (const Node* hn = pGraph.getNode(hoveredNodeId)) {
                    ImGui::BeginTooltip();
                    if (hn->isVirtualTerminal()) {
                        const std::string rName = getResourceDisplayName(pkg, hn->virtual_resource_key);
                        const char* termKindLabel = "Desired Output";
                        if (hn->kind == NodeKind::ResourceSource) {
                            const bool isPackRaw = st.cached_index && st.cached_index->isExplicitRaw(hn->virtual_resource_key);
                            const bool isNatRaw = st.cached_index && st.cached_index->isNaturalRaw(hn->virtual_resource_key);
                            termKindLabel = isPackRaw ? "Input Source · Pack Raw"
                                                      : (isNatRaw ? "Input Source · Auto Raw"
                                                                  : "Input Source · Ready");
                        } else if (hn->kind == NodeKind::ResourceSink) {
                            for (const auto& tspec : st.req.targets) {
                                if (tspec.resource_id == hn->virtual_resource_key &&
                                    tspec.mode == GeneratorTargetMode::CoProduct) {
                                    termKindLabel = "Co-product Export";
                                    break;
                                }
                            }
                        }
                        ImGui::Text("%s (%s)", rName.c_str(), termKindLabel);
                        if (!hn->output_ports.empty()) {
                            if (const Port* p = pGraph.getPort(hn->output_ports.front())) {
                                ScopedFont mf(mathFont);
                                ImGui::Text("Rate: %s", formatResourceDisplayRateWithUnit(pGraph, p->resource_key, p->rate).c_str());
                            }
                        } else if (!hn->input_ports.empty()) {
                            if (const Port* p = pGraph.getPort(hn->input_ports.front())) {
                                ScopedFont mf(mathFont);
                                ImGui::Text("Rate: %s", formatResourceDisplayRateWithUnit(pGraph, p->resource_key, p->rate).c_str());
                            }
                        }
                        if (hn->kind == NodeKind::ResourceSource) {
                            ImGui::Separator();
                            ImGui::TextDisabled("Click to Cap or Disable (0)");
                        }
                    } else {
                        const Machine* mach = pkg.findMachine(hn->machine_key);
                        ImGui::Text("%s", hn->name.c_str());
                        if (mach) {
                            ImGui::TextDisabled("%s × %s",
                                                mach->name.c_str(),
                                                numfmt::formatNumber(hn->machine_count, pGraph.getDisplayPrecision()).c_str());
                        }
                        const auto paramSummary = collectPreviewNodeParamSummary(pkg, pGraph, *hn);
                        for (const auto& [pLbl, pVal] : paramSummary) {
                            ImGui::Text("%s: %s", pLbl.c_str(), pVal.c_str());
                        }
                        if (const auto* nm = pSolver.getNodeMetrics(hn->id)) {
                            for (const auto& mval : nm->metrics) {
                                if (!mval.enabled || mval.status == gamedata::EvalStatus::ERROR) continue;
                                if (const auto* mdef = pkg.findMetric(mval.metric_id)) {
                                    const std::string mLbl = mdef->label.empty() ? mdef->id : mdef->label;
                                    ImGui::Text("%s: %s", mLbl.c_str(),
                                                formatMetricValueString(*mdef, mval.value, pGraph).c_str());
                                }
                            }
                        }
                        ImGui::Separator();
                        ImGui::TextDisabled("Click: Disable Recipe / Machine / Alternates · Shift+Click: Quick Blacklist");
                    }
                    ImGui::EndTooltip();
                }
            } else if (hoveredConnId != static_cast<uint64_t>(-1)) {
                if (const Connection* hc = pGraph.getConnection(hoveredConnId)) {
                    ImGui::BeginTooltip();
                    ImGui::Text("%s", getResourceDisplayName(pkg, hc->resource_key).c_str());
                    {
                        ScopedFont mf(mathFont);
                        ImGui::Text("Flow: %s", formatResourceDisplayRateWithUnit(pGraph, hc->resource_key, hc->rate).c_str());
                    }
                    ImGui::EndTooltip();
                }
            }
        }

        // Direct Node Action Popover (G5, §2.6)
        if (st.open_preview_node_popover) {
            ImGui::OpenPopup("##gen_preview_node_popover");
            st.open_preview_node_popover = false;
        }
        if (ImGui::BeginPopup("##gen_preview_node_popover")) {
            const Node* targetNode = pGraph.getNode(st.clicked_preview_node_id);
            if (!targetNode) {
                ImGui::CloseCurrentPopup();
            } else if (targetNode->kind == NodeKind::ResourceSource) {
                const std::string resId = targetNode->virtual_resource_key;
                const std::string resName = getResourceDisplayName(pkg, resId);
                ImGui::TextUnformatted(resName.c_str());
                if (!targetNode->output_ports.empty()) {
                    if (const Port* p = pGraph.getPort(targetNode->output_ports.front())) {
                        ImGui::TextDisabled("Current used: %s",
                                            formatResourceDisplayRateWithUnit(pGraph, resId, p->rate).c_str());
                    }
                }
                ImGui::Separator();
                if (ImGui::MenuItem("Disable Input (Set to 0)")) {
                    blacklistFromGenerator(GeneratorBlacklistKind::ResourceInput, resId, resName);
                    ImGui::CloseCurrentPopup();
                }
                ImGui::Separator();
                ImGui::TextDisabled("Input Priority:");
                {
                    GeneratorInputPriority curPrio = GeneratorInputPriority::Normal;
                    for (const auto& inp : st.req.inputs) {
                        if (inp.resource_id == resId) {
                            curPrio = inp.priority;
                            break;
                        }
                    }
                    const GeneratorInputPriority prios[] = {
                        GeneratorInputPriority::Free,
                        GeneratorInputPriority::Abundant,
                        GeneratorInputPriority::Normal,
                        GeneratorInputPriority::Scarce,
                        GeneratorInputPriority::Precious
                    };
                    for (size_t pi = 0; pi < 5; ++pi) {
                        if (pi > 0) ImGui::SameLine(0.0f, 4.0f);
                        const bool activePrio = (curPrio == prios[pi]);
                        if (activePrio) {
                            ImGui::PushStyleColor(ImGuiCol_Button, pal.accent);
                            ImGui::PushStyleColor(ImGuiCol_Text, ui_icons::contrastingTextColor(pal.accent));
                        }
                        const std::string pLbl = std::string(generatorInputPriorityBadge(prios[pi])) + "##pop_p_" + std::to_string(pi);
                        if (ImGui::SmallButton(pLbl.c_str())) {
                            bool found = false;
                            for (auto& inp : st.req.inputs) {
                                if (inp.resource_id == resId) {
                                    inp.priority = prios[pi];
                                    found = true;
                                    break;
                                }
                            }
                            if (!found) {
                                addOrUpdateInput(resId, /*enabled=*/true, /*unlimited=*/true, 0.0);
                                for (auto& inp : st.req.inputs) {
                                    if (inp.resource_id == resId) {
                                        inp.priority = prios[pi];
                                        break;
                                    }
                                }
                            }
                            markMutated();
                            ImGui::CloseCurrentPopup();
                        }
                        if (activePrio) ImGui::PopStyleColor(2);
                        if (ImGui::IsItemHovered()) {
                            ImGui::SetTooltip("%s", generatorInputPriorityLabel(prios[pi]));
                        }
                    }
                }
                ImGui::Separator();
                ImGui::TextDisabled("Set Rate Cap (%s):", m_graph->formatResourceRateSuffix(resId).c_str());
                // Find existing cap if any
                std::string curCapExpr;
                double curCapCanon = 0.0;
                gamedata::RateUnit curCapUnit = m_graph->getRateUnit();
                bool hasCap = false;
                for (const auto& inp : st.req.inputs) {
                    if (inp.resource_id == resId && inp.enabled && !inp.unlimited) {
                        curCapExpr = inp.limit_expr;
                        curCapCanon = inp.canonical_limit_per_s;
                        curCapUnit = inp.limit_unit;
                        hasCap = true;
                        break;
                    }
                }
                MathInputConfig capCfg;
                capCfg.label = "##pop_cap";
                capCfg.width = 140.0f;
                capCfg.placeholder = "inf";
                capCfg.allow_empty = true;
                capCfg.eval_options.allow_negative = false;
                capCfg.display_precision = m_graph->getDisplayPrecision();
                capCfg.preview_unit_suffix = m_graph->formatResourceRateSuffix(resId);
                if (auto si = m_graph->resourceSiUnitSpec(resId)) {
                    capCfg.eval_options.si_unit = si;
                }
                if (hasCap) {
                    capCfg.stored_formula = curCapExpr;
                    capCfg.edit_formula = buildResourceRateEditExpr(*m_graph, resId, curCapExpr, curCapUnit, curCapCanon);
                    const double dispVal = m_graph->toResourceDisplayRate(resId, curCapCanon);
                    capCfg.display_value_text = numfmt::formatNumber(dispVal, m_graph->getDisplayPrecision());
                } else {
                    capCfg.display_value_text = "inf";
                }
                const MathInputResult capRes = drawMathInput(st.popover_cap_math_session, capCfg);
                if (capRes.committed) {
                    if (capRes.is_empty) {
                        addOrUpdateInput(resId, /*enabled=*/true, /*unlimited=*/true, 0.0);
                    } else if (capRes.valid) {
                        if (capRes.value <= 1e-12) {
                            blacklistFromGenerator(GeneratorBlacklistKind::ResourceInput, resId, resName);
                        } else {
                            addOrUpdateInput(resId, /*enabled=*/true, /*unlimited=*/false,
                                             m_graph->fromResourceDisplayRate(resId, capRes.value),
                                             capRes.current_text);
                        }
                    }
                    ImGui::CloseCurrentPopup();
                }
                ImGui::SameLine();
                if (ImGui::SmallButton("Unlimited##pop_unlim")) {
                    addOrUpdateInput(resId, /*enabled=*/true, /*unlimited=*/true, 0.0);
                    ImGui::CloseCurrentPopup();
                }
            } else if (!targetNode->isVirtualTerminal()) {
                const Recipe* rec = pkg.findRecipe(targetNode->selected_recipe_key);
                const Machine* mach = pkg.findMachine(targetNode->machine_key);
                const std::string recName = (rec && !rec->name.empty()) ? rec->name : targetNode->selected_recipe_key;
                const std::string machName = (mach && !mach->name.empty()) ? mach->name : targetNode->machine_key;

                ImGui::TextUnformatted(recName.c_str());
                ImGui::TextDisabled("%s × %s",
                                    machName.c_str(),
                                    numfmt::formatNumber(targetNode->machine_count, pGraph.getDisplayPrecision()).c_str());
                const auto popParams = collectPreviewNodeParamSummary(pkg, pGraph, *targetNode);
                if (!popParams.empty()) {
                    std::string pLine;
                    for (size_t pi = 0; pi < popParams.size(); ++pi) {
                        if (pi > 0) pLine += " · ";
                        pLine += popParams[pi].first + ": " + popParams[pi].second;
                    }
                    ImGui::TextDisabled("%s", pLine.c_str());
                }
                ImGui::Separator();

                if (ImGui::MenuItem(("Disable Recipe \"" + recName + "\"").c_str())) {
                    blacklistFromGenerator(GeneratorBlacklistKind::Recipe, targetNode->selected_recipe_key, recName);
                    ImGui::CloseCurrentPopup();
                }
                if (ImGui::MenuItem(("Disable Machine \"" + machName + "\"").c_str())) {
                    blacklistFromGenerator(GeneratorBlacklistKind::Machine, targetNode->machine_key, machName);
                    ImGui::CloseCurrentPopup();
                }

                // Determine primary output resource for "Browse Alternate Recipes"
                std::string primaryOutRes;
                for (uint64_t pid : targetNode->output_ports) {
                    if (const Port* p = pGraph.getPort(pid); p && p->active && !p->resource_key.empty()) {
                        primaryOutRes = p->resource_key;
                        break;
                    }
                }
                if (!primaryOutRes.empty()) {
                    const std::string outName = getResourceDisplayName(pkg, primaryOutRes);
                    ImGui::Separator();
                    if (ImGui::Selectable(("Browse Alternate Recipes for \"" + outName + "\"...").c_str(),
                                          st.show_alternates_browser, ImGuiSelectableFlags_DontClosePopups)) {
                        st.show_alternates_browser = !st.show_alternates_browser;
                        if (st.show_alternates_browser) {
                            st.alternates_resource_id = primaryOutRes;
                            st.alternates_recipe_indices.clear();
                            if (st.cached_index) {
                                if (auto it = pkg.resource_index.find(primaryOutRes); it != pkg.resource_index.end()) {
                                    st.alternates_recipe_indices = st.cached_index->producersOf(static_cast<uint32_t>(it->second));
                                }
                            } else {
                                for (uint32_t ri = 0; ri < pkg.recipes.size(); ++ri) {
                                    for (const auto& op : pkg.recipes[ri].out) {
                                        if (op.res.has_value() && *op.res == primaryOutRes) {
                                            st.alternates_recipe_indices.push_back(ri);
                                            break;
                                        }
                                    }
                                }
                            }
                        }
                    }

                    if (st.show_alternates_browser) {
                        std::unordered_set<std::string> blRecipes;
                        for (const auto& e : st.req.blacklist) {
                            if (e.kind == GeneratorBlacklistKind::Recipe) blRecipes.insert(e.id);
                        }
                        const float listH = std::min(220.0f, std::max(60.0f, static_cast<float>(st.alternates_recipe_indices.size()) * (frameH + 4.0f) + 12.0f));
                        if (ImGui::BeginChild("##gen_alts_list", ImVec2(360.0f, listH), ImGuiChildFlags_Borders)) {
                            const auto& vis = m_graph->getEntityVisibility();
                            for (uint32_t rIdx : st.alternates_recipe_indices) {
                                if (rIdx >= pkg.recipes.size() || !vis.isRecipeVisible(rIdx)) continue;
                                const Recipe& ar = pkg.recipes[rIdx];
                                const bool isCur = (ar.id == targetNode->selected_recipe_key);
                                const bool isBl = (blRecipes.count(ar.id) > 0);
                                ImGui::PushID(static_cast<int>(rIdx));
                                if (isBl) {
                                    if (ImGui::SmallButton("Restore")) {
                                        restoreFromGeneratorBlacklist(GeneratorBlacklistKind::Recipe, ar.id);
                                    }
                                } else {
                                    if (ImGui::SmallButton("Blacklist")) {
                                        blacklistFromGenerator(GeneratorBlacklistKind::Recipe, ar.id, ar.name.empty() ? ar.id : ar.name);
                                    }
                                }
                                ImGui::SameLine();
                                const std::string aLabel = ar.name.empty() ? ar.id : ar.name;
                                if (isCur) {
                                    ImGui::TextColored(pal.accent, "%s (Current)", aLabel.c_str());
                                } else if (isBl) {
                                    ImGui::TextDisabled("%s (Blacklisted)", aLabel.c_str());
                                } else {
                                    ImGui::TextUnformatted(aLabel.c_str());
                                }
                                ImGui::PopID();
                            }
                        }
                        ImGui::EndChild();
                    }
                }
            }
            ImGui::EndPopup();
        }

        ImGui::EndChild();
    };

    auto drawSummaryTab = [&]() {
        if (!st.last_result || st.last_result->status != GeneratorStatus::Success ||
            !st.last_result->preview_graph) {
            ImGui::TextDisabled("Generate a feasible production line to inspect its summary.");
            return;
        }
        const GeneratorResult& res = *st.last_result;
        const FactoryGraph& pGraph = *res.preview_graph;

        if (!ImGui::BeginChild("##gen_summary_scroll", ImVec2(0.0f, 0.0f), ImGuiChildFlags_Borders)) {
            ImGui::EndChild();
            return;
        }

        // 1. Inputs Used (with quick Cap / Disable 0 actions)
        if (ImGui::CollapsingHeader("Inputs Used###gen_sum_inputs", ImGuiTreeNodeFlags_DefaultOpen)) {
            if (res.used_inputs.empty()) {
                ImGui::TextDisabled("No external inputs required.");
            } else {
                for (size_t i = 0; i < res.used_inputs.size(); ++i) {
                    const auto& ui = res.used_inputs[i];
                    ImGui::PushID(static_cast<int>(i));
                    const Resource* r = pkg.findResource(ui.resource_id);
                    const std::string rName = r && !r->name.empty() ? r->name : ui.resource_id;
                    if (r) {
                        ImTextureID tex = IconCache::instance().getResourceIcon(m_iconPackageId, *r);
                        const ImVec2 p = ImGui::GetCursorScreenPos();
                        const float iy = p.y + (frameH - iconSm) * 0.5f;
                        ImGui::GetWindowDrawList()->AddImage(tex, ImVec2(p.x, iy), ImVec2(p.x + iconSm, iy + iconSm));
                        ImGui::Dummy(ImVec2(iconSm, frameH));
                        ImGui::SameLine(0.0f, 6.0f);
                    }
                    const std::string rateStr = formatResourceDisplayRateWithUnit(pGraph, ui.resource_id, ui.rate_per_s);
                    const float rateW = calcFontTextSize(mathFont, fontSize, rateStr).x;
                    const float capW = ImGui::CalcTextSize("Cap").x + 12.0f;
                    const float disW = ImGui::CalcTextSize("Disable").x + 12.0f;
                    const float rightW = rateW + capW + disW + 18.0f;
                    const char* rawTag = ui.is_natural_raw ? "(Raw)" : "(Ready)";
                    const float tagW = ImGui::CalcTextSize(rawTag).x + 8.0f;
                    const float nameMaxW = std::max(44.0f, ImGui::GetContentRegionAvail().x - rightW - tagW - 8.0f);
                    const std::string truncName = truncateForFontSize(uiFont, fontSize, rName, nameMaxW);

                    ImGui::AlignTextToFramePadding();
                    ImGui::TextUnformatted(truncName.c_str());
                    if (ImGui::IsItemHovered()) {
                        const bool isPackRaw = st.cached_index && st.cached_index->isExplicitRaw(ui.resource_id);
                        ImGui::SetTooltip("%s (%s)\n%s",
                                          rName.c_str(), ui.resource_id.c_str(),
                                          isPackRaw ? "Pack-declared raw resource"
                                                    : (ui.is_natural_raw ? "Natural raw resource" : "Ready input"));
                    }
                    ImGui::SameLine();
                    ImGui::TextDisabled("%s", rawTag);

                    const float rem = ImGui::GetContentRegionAvail().x;
                    if (rem > rightW) {
                        ImGui::SameLine(ImGui::GetCursorPosX() + rem - rightW);
                    } else {
                        ImGui::SameLine();
                    }
                    {
                        ScopedFont mf(mathFont);
                        ImGui::TextUnformatted(rateStr.c_str());
                    }
                    ImGui::SameLine(0.0f, 6.0f);
                    if (ImGui::SmallButton("Cap##sum_cap")) {
                        addOrUpdateInput(ui.resource_id, /*enabled=*/true, /*unlimited=*/false, ui.rate_per_s);
                    }
                    if (ImGui::IsItemHovered()) {
                        ImGui::SetTooltip("Pin current rate (%s) as a cap in Available Inputs", rateStr.c_str());
                    }
                    ImGui::SameLine(0.0f, 4.0f);
                    if (ImGui::SmallButton("Disable##sum_dis")) {
                        blacklistFromGenerator(GeneratorBlacklistKind::ResourceInput, ui.resource_id, rName);
                    }
                    ImGui::PopID();
                }
            }
            ImGui::Spacing();
        }

        // 2. Desired Outputs
        if (ImGui::CollapsingHeader("Desired Outputs###gen_sum_outputs", ImGuiTreeNodeFlags_DefaultOpen)) {
            for (const auto& pt : res.produced_targets) {
                const Resource* r = pkg.findResource(pt.resource_id);
                const std::string rName = r && !r->name.empty() ? r->name : pt.resource_id;
                if (r) {
                    ImTextureID tex = IconCache::instance().getResourceIcon(m_iconPackageId, *r);
                    const ImVec2 p = ImGui::GetCursorScreenPos();
                    const float iy = p.y + (frameH - iconSm) * 0.5f;
                    ImGui::GetWindowDrawList()->AddImage(tex, ImVec2(p.x, iy), ImVec2(p.x + iconSm, iy + iconSm));
                    ImGui::Dummy(ImVec2(iconSm, frameH));
                    ImGui::SameLine(0.0f, 6.0f);
                }
                const std::string rateStr = formatResourceDisplayRateWithUnit(pGraph, pt.resource_id, pt.rate_per_s);
                const float rateW = calcFontTextSize(mathFont, fontSize, rateStr).x;
                const std::string dispLabel = pt.is_coproduct ? (rName + " (Auto)") : rName;
                const float nameMaxW = std::max(48.0f, ImGui::GetContentRegionAvail().x - rateW - 14.0f);
                const std::string truncName = truncateForFontSize(uiFont, fontSize, dispLabel, nameMaxW);
                ImGui::AlignTextToFramePadding();
                ImGui::TextUnformatted(truncName.c_str());
                if (truncName != dispLabel && ImGui::IsItemHovered()) {
                    ImGui::SetTooltip("%s (%s)", dispLabel.c_str(), pt.resource_id.c_str());
                }
                const float rem = ImGui::GetContentRegionAvail().x;
                if (rem > rateW + 8.0f) {
                    ImGui::SameLine(ImGui::GetCursorPosX() + rem - rateW - 4.0f);
                } else {
                    ImGui::SameLine();
                }
                ScopedFont mf(mathFont);
                ImGui::TextColored(pal.statusOk, "%s", rateStr.c_str());
            }
            ImGui::Spacing();
        }

        // 3. Excess / Byproducts
        if (!res.excess_byproducts.empty() || !st.req.forbid_excess_resources.empty()) {
            char bypHdr[64];
            std::snprintf(bypHdr, sizeof(bypHdr), "Excess / Byproducts (%zu)###gen_sum_byp", res.excess_byproducts.size());
            if (ImGui::CollapsingHeader(bypHdr, ImGuiTreeNodeFlags_DefaultOpen)) {
                std::string pendingForbidByp;
                for (size_t bi = 0; bi < res.excess_byproducts.size(); ++bi) {
                    const auto& bx = res.excess_byproducts[bi];
                    ImGui::PushID(static_cast<int>(bi) + 40000);
                    const Resource* r = pkg.findResource(bx.resource_id);
                    const std::string rName = r && !r->name.empty() ? r->name : bx.resource_id;
                    if (r) {
                        ImTextureID tex = IconCache::instance().getResourceIcon(m_iconPackageId, *r);
                        const ImVec2 p = ImGui::GetCursorScreenPos();
                        const float iy = p.y + (frameH - iconSm) * 0.5f;
                        ImGui::GetWindowDrawList()->AddImage(tex, ImVec2(p.x, iy), ImVec2(p.x + iconSm, iy + iconSm));
                        ImGui::Dummy(ImVec2(iconSm, frameH));
                        ImGui::SameLine(0.0f, 6.0f);
                    }
                    const std::string rateStr = "+" + formatResourceDisplayRateWithUnit(pGraph, bx.resource_id, bx.rate_per_s);
                    const float rateW = calcFontTextSize(mathFont, fontSize, rateStr).x;
                    const bool canRecycleBtn = (st.req.byproduct_policy != GeneratorByproductPolicy::ForbidExcess) &&
                                               (st.req.forbid_excess_resources.count(bx.resource_id) == 0);
                    const float recW = canRecycleBtn ? (ImGui::CalcTextSize("Recycle").x + 12.0f) : 0.0f;
                    const float rightW = rateW + (canRecycleBtn ? (recW + 8.0f) : 0.0f) + 6.0f;
                    const float nameMaxW = std::max(48.0f, ImGui::GetContentRegionAvail().x - rightW - 8.0f);
                    const std::string truncName = truncateForFontSize(uiFont, fontSize, rName, nameMaxW);
                    ImGui::AlignTextToFramePadding();
                    ImGui::TextUnformatted(truncName.c_str());
                    if (truncName != rName && ImGui::IsItemHovered()) {
                        ImGui::SetTooltip("%s (%s)", rName.c_str(), bx.resource_id.c_str());
                    }
                    const float rem = ImGui::GetContentRegionAvail().x;
                    if (rem > rightW) {
                        ImGui::SameLine(ImGui::GetCursorPosX() + rem - rightW);
                    } else {
                        ImGui::SameLine();
                    }
                    {
                        ScopedFont mf(mathFont);
                        ImGui::TextColored(pal.statusWarning, "%s", rateStr.c_str());
                    }
                    if (canRecycleBtn) {
                        ImGui::SameLine(0.0f, 6.0f);
                        if (ImGui::SmallButton("Recycle##sum_rec_byp")) {
                            pendingForbidByp = bx.resource_id;
                        }
                        if (ImGui::IsItemHovered()) {
                            ImGui::SetTooltip("Force zero excess for '%s' (recycle or sink this byproduct only, keeping other exports).",
                                              rName.c_str());
                        }
                    }
                    ImGui::PopID();
                }
                if (!pendingForbidByp.empty()) {
                    st.req.forbid_excess_resources.insert(pendingForbidByp);
                    markMutated();
                }
                if (!st.req.forbid_excess_resources.empty()) {
                    std::vector<std::string> sortedRecycled(
                        st.req.forbid_excess_resources.begin(), st.req.forbid_excess_resources.end());
                    std::sort(sortedRecycled.begin(), sortedRecycled.end());
                    std::string removeRecId;
                    ImGui::TextDisabled("Forced Recycle:");
                    for (size_t ri = 0; ri < sortedRecycled.size(); ++ri) {
                        ImGui::SameLine(0.0f, 6.0f);
                        const std::string& rid = sortedRecycled[ri];
                        const std::string rName = getResourceDisplayName(pkg, rid);
                        ImGui::PushID(static_cast<int>(ri) + 45000);
                        if (ImGui::SmallButton((rName + " x##sum_unrec").c_str())) {
                            removeRecId = rid;
                        }
                        if (ImGui::IsItemHovered()) {
                            ImGui::SetTooltip("Click to allow excess for '%s' again.", rName.c_str());
                        }
                        ImGui::PopID();
                    }
                    if (!removeRecId.empty()) {
                        st.req.forbid_excess_resources.erase(removeRecId);
                        markMutated();
                    }
                }
                if (!res.excess_byproducts.empty() && st.req.byproduct_policy != GeneratorByproductPolicy::ForbidExcess) {
                    if (ImGui::SmallButton("Switch to Forbid Excess##sum_forbid_byp")) {
                        st.req.byproduct_policy = GeneratorByproductPolicy::ForbidExcess;
                        markMutated();
                    }
                    if (!st.req.allow_disposal_sinks) ImGui::SameLine();
                }
                if (!res.excess_byproducts.empty() && !st.req.allow_disposal_sinks) {
                    if (ImGui::SmallButton("Enable Disposal Sinks##sum_en_sinks")) {
                        st.req.allow_disposal_sinks = true;
                        markMutated();
                    }
                }
                ImGui::Spacing();
            }
        }

        // 4. Machines BOM & Pack Metrics from cached computeScopedTotals()
        if (st.preview_totals_valid) {
            for (size_t si = 0; si < st.preview_totals.sections.size(); ++si) {
                const auto& sec = st.preview_totals.sections[si];
                if (!sec.visible) continue;
                if (sec.kind == gamedata::PanelBlockKind::GroupBreakdown && !sec.groups.empty()) {
                    const std::string hdr = (sec.title.empty() ? "Machines BOM" : sec.title) +
                                            "###gen_sum_gb_" + std::to_string(si);
                    if (ImGui::CollapsingHeader(hdr.c_str(), ImGuiTreeNodeFlags_DefaultOpen)) {
                        for (size_t gi = 0; gi < sec.groups.size(); ++gi) {
                            const auto& g = sec.groups[gi];
                            ImGui::PushID(static_cast<int>(si * 10000 + gi));
                            const Machine* mach = pkg.findMachine(g.machine_key);
                            if (mach) {
                                ImTextureID tex = g.variant_icon_id.empty()
                                    ? IconCache::instance().getMachineIcon(m_iconPackageId, *mach)
                                    : IconCache::instance().getMachineIcon(m_iconPackageId, *mach, g.variant_icon_id);
                                const ImVec2 p = ImGui::GetCursorScreenPos();
                                const float iy = p.y + (frameH - iconSm) * 0.5f;
                                ImGui::GetWindowDrawList()->AddImage(tex, ImVec2(p.x, iy), ImVec2(p.x + iconSm, iy + iconSm));
                                ImGui::Dummy(ImVec2(iconSm, frameH));
                                ImGui::SameLine(0.0f, 6.0f);
                            }
                            const std::string cntStr =
                                numfmt::formatNumber(g.rounded_machines, numfmt::DisplayPrecision::Fixed0) +
                                " (" + numfmt::formatNumber(g.exact_machines, pGraph.getDisplayPrecision()) + ")";
                            const float cntW = calcFontTextSize(mathFont, fontSize, cntStr).x;
                            const bool canDisableMach = (mach != nullptr && !g.machine_key.empty());
                            const float disW = canDisableMach ? (ImGui::CalcTextSize("Disable").x + 12.0f) : 0.0f;
                            const float rightW = cntW + (canDisableMach ? (disW + 10.0f) : 0.0f) + 6.0f;
                            const float badgeW = g.badge_text.empty()
                                ? 0.0f
                                : (ImGui::CalcTextSize(g.badge_text.c_str()).x + ImGui::CalcTextSize("[]").x + 8.0f);
                            const float lblMaxW = std::max(44.0f, ImGui::GetContentRegionAvail().x - rightW - badgeW - 8.0f);
                            const std::string truncLbl = truncateForFontSize(uiFont, fontSize, g.label, lblMaxW);

                            ImGui::AlignTextToFramePadding();
                            ImGui::TextUnformatted(truncLbl.c_str());
                            if (truncLbl != g.label && ImGui::IsItemHovered()) {
                                ImGui::SetTooltip("%s", g.label.c_str());
                            }
                            if (!g.badge_text.empty()) {
                                ImGui::SameLine(0.0f, 4.0f);
                                ImGui::TextDisabled("[%s]", g.badge_text.c_str());
                            }
                            const float rem = ImGui::GetContentRegionAvail().x;
                            if (rem > rightW) {
                                ImGui::SameLine(ImGui::GetCursorPosX() + rem - rightW);
                            } else {
                                ImGui::SameLine();
                            }
                            {
                                ScopedFont mf(mathFont);
                                ImGui::TextUnformatted(cntStr.c_str());
                            }
                            if (canDisableMach) {
                                ImGui::SameLine(0.0f, 6.0f);
                                if (ImGui::SmallButton("Disable##sum_dis_mach")) {
                                    const std::string mLabel = mach->name.empty() ? mach->id : mach->name;
                                    blacklistFromGenerator(GeneratorBlacklistKind::Machine, g.machine_key, mLabel);
                                }
                                if (ImGui::IsItemHovered()) {
                                    ImGui::SetTooltip("Disable machine '%s' in Generator (adds to Blacklist)",
                                                      mach->name.empty() ? mach->id.c_str() : mach->name.c_str());
                                }
                            }
                            ImGui::PopID();
                        }
                        ImGui::Spacing();
                    }
                } else if (sec.kind == gamedata::PanelBlockKind::MetricsSummary && !sec.metrics.empty()) {
                    const std::string hdr = (sec.title.empty() ? "Pack Metrics" : sec.title) +
                                            "###gen_sum_met_" + std::to_string(si);
                    if (ImGui::CollapsingHeader(hdr.c_str(), ImGuiTreeNodeFlags_DefaultOpen)) {
                        char tblId[48];
                        std::snprintf(tblId, sizeof(tblId), "##gen_sum_metrics_%zu", si);
                        drawMetricsSummaryBlock(sec.metrics, tblId);
                        ImGui::Spacing();
                    }
                }
            }
        }

        ImGui::EndChild();
    };

    auto drawBlacklistTab = [&]() {
        const auto ordered = orderedBlacklistNewestFirst(st.req);
        const bool hasEntries = !ordered.empty();

        ImGui::BeginDisabled(!hasEntries);
        if (ImGui::SmallButton("Undo Last##gen_bl_undo")) {
            undoLastGeneratorBlacklist();
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("Clear All##gen_bl_clear")) {
            clearGeneratorBlacklist();
        }
        ImGui::EndDisabled();

        ImGui::SameLine();
        if (ImGui::SmallButton("+ Disable Machine...##gen_bl_add_mach")) {
            st.open_machine_blacklist_popup = true;
            st.machine_bl_focus_search = true;
            st.machine_bl_search[0] = '\0';
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Search and quickly disable/re-enable machines (e.g. out-of-tier multiblocks).");
        }

        if (!pkg.game.id.empty()) {
            const size_t presetCount =
                SettingsManager::instance().getGeneratorBlacklistPresets(pkg.game.id).size();
            char presetBtnLbl[64];
            if (presetCount > 0) {
                std::snprintf(presetBtnLbl, sizeof(presetBtnLbl), "Presets (%zu)##gen_bl_presets", presetCount);
            } else {
                std::snprintf(presetBtnLbl, sizeof(presetBtnLbl), "Presets##gen_bl_presets");
            }
            ImGui::SameLine();
            if (ImGui::SmallButton(presetBtnLbl)) {
                st.open_blacklist_presets_popup = true;
                st.preset_name_focus = true;
                st.preset_name_buf[0] = '\0';
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Save, apply, merge, or delete reusable machine blacklist presets for %s.",
                                  pkg.game.name.empty() ? pkg.game.id.c_str() : pkg.game.name.c_str());
            }
        }

        if (st.open_machine_blacklist_popup) {
            ImGui::OpenPopup("##gen_machine_blacklist_popup");
            st.open_machine_blacklist_popup = false;
        }
        ImGui::SetNextWindowSizeConstraints(ImVec2(340.0f, 160.0f), ImVec2(520.0f, 520.0f));
        if (ImGui::BeginPopup("##gen_machine_blacklist_popup")) {
            if (st.machine_bl_focus_search) {
                ImGui::SetKeyboardFocusHere();
                st.machine_bl_focus_search = false;
            }
            ImGui::SetNextItemWidth(320.0f);
            ImGui::InputTextWithHint("##gen_mach_bl_search", "Search machines (e.g. mega, industrial)...",
                                     st.machine_bl_search, sizeof(st.machine_bl_search));
            if (ImGui::IsKeyPressed(ImGuiKey_Escape)) {
                ImGui::CloseCurrentPopup();
            }
            const std::string qLower = toLowerAsciiLocal(st.machine_bl_search);
            std::unordered_set<std::string> blMachIds;
            for (const auto& e : st.req.blacklist) {
                if (e.kind == GeneratorBlacklistKind::Machine) blMachIds.insert(e.id);
            }
            const auto& vis = m_graph->getEntityVisibility();
            std::vector<uint32_t> matchMachIndices;
            matchMachIndices.reserve(pkg.machines.size());
            for (uint32_t mi = 0; mi < pkg.machines.size(); ++mi) {
                if (!vis.isMachineVisible(mi) && blMachIds.count(pkg.machines[mi].id) == 0) continue;
                const auto& m = pkg.machines[mi];
                const std::string mName = m.name.empty() ? m.id : m.name;
                if (!qLower.empty()) {
                    if (toLowerAsciiLocal(mName).find(qLower) == std::string::npos &&
                        toLowerAsciiLocal(m.id).find(qLower) == std::string::npos) {
                        continue;
                    }
                }
                matchMachIndices.push_back(mi);
            }
            std::sort(matchMachIndices.begin(), matchMachIndices.end(), [&](uint32_t a, uint32_t b) {
                const bool aBl = blMachIds.count(pkg.machines[a].id) > 0;
                const bool bBl = blMachIds.count(pkg.machines[b].id) > 0;
                if (aBl != bBl) return aBl > bBl;
                const std::string& na = pkg.machines[a].name.empty() ? pkg.machines[a].id : pkg.machines[a].name;
                const std::string& nb = pkg.machines[b].name.empty() ? pkg.machines[b].id : pkg.machines[b].name;
                return toLowerAsciiLocal(na) < toLowerAsciiLocal(nb);
            });

            ImGui::TextDisabled("%zu machines · Click toggle to disable/restore", matchMachIndices.size());
            ImGui::Separator();
            if (ImGui::BeginChild("##gen_mach_bl_list", ImVec2(324.0f, 260.0f), ImGuiChildFlags_None)) {
                for (uint32_t mi : matchMachIndices) {
                    const auto& m = pkg.machines[mi];
                    const std::string mLabel = m.name.empty() ? m.id : m.name;
                    const bool isBl = blMachIds.count(m.id) > 0;
                    ImGui::PushID(static_cast<int>(mi));
                    if (isBl) {
                        if (ImGui::SmallButton("Restore")) {
                            restoreFromGeneratorBlacklist(GeneratorBlacklistKind::Machine, m.id);
                        }
                    } else {
                        if (ImGui::SmallButton("Disable")) {
                            blacklistFromGenerator(GeneratorBlacklistKind::Machine, m.id, mLabel);
                        }
                    }
                    ImGui::SameLine(0.0f, 6.0f);
                    ImTextureID tex = IconCache::instance().getMachineIcon(m_iconPackageId, m);
                    if (tex != 0) {
                        const ImVec2 p = ImGui::GetCursorScreenPos();
                        const float iy = p.y + (frameH - iconSm) * 0.5f;
                        ImGui::GetWindowDrawList()->AddImage(tex, ImVec2(p.x, iy), ImVec2(p.x + iconSm, iy + iconSm));
                        ImGui::Dummy(ImVec2(iconSm, frameH));
                        ImGui::SameLine(0.0f, 6.0f);
                    }
                    ImGui::AlignTextToFramePadding();
                    if (isBl) {
                        ImGui::TextDisabled("%s", mLabel.c_str());
                    } else {
                        ImGui::TextUnformatted(mLabel.c_str());
                    }
                    if (ImGui::IsItemHovered()) {
                        ImGui::SetTooltip("%s (%s)", mLabel.c_str(), m.id.c_str());
                    }
                    ImGui::PopID();
                }
            }
            ImGui::EndChild();
            ImGui::EndPopup();
        }

        ImGui::SameLine();
        ImGui::TextDisabled("|");
        auto blChip = [&](const char* lbl, int mode) {
            ImGui::SameLine(0.0f, 4.0f);
            const bool active = (st.blacklist_filter == mode);
            if (active) {
                ImGui::PushStyleColor(ImGuiCol_Button, pal.accent);
                ImGui::PushStyleColor(ImGuiCol_Text, ui_icons::contrastingTextColor(pal.accent));
            }
            if (ImGui::SmallButton(lbl)) {
                st.blacklist_filter = mode;
            }
            if (active) ImGui::PopStyleColor(2);
        };
        blChip("All##blf_all", 0);
        blChip("Recipes##blf_rec", 1);
        blChip("Machines##blf_mach", 2);
        blChip("Inputs##blf_inp", 3);

        ImGui::Separator();

        if (!ImGui::BeginChild("##gen_bl_scroll", ImVec2(0.0f, 0.0f), ImGuiChildFlags_Borders)) {
            ImGui::EndChild();
            return;
        }

        if (ordered.empty()) {
            ImGui::TextDisabled("No blacklisted recipes, machines, or disabled inputs.\nClick any node in Preview Graph to disable it.");
        } else {
            size_t shown = 0;
            for (size_t i = 0; i < ordered.size(); ++i) {
                const auto& entry = ordered[i];
                if (st.blacklist_filter == 1 && entry.kind != GeneratorBlacklistKind::Recipe) continue;
                if (st.blacklist_filter == 2 && entry.kind != GeneratorBlacklistKind::Machine) continue;
                if (st.blacklist_filter == 3 && entry.kind != GeneratorBlacklistKind::ResourceInput) continue;
                ++shown;

                ImGui::PushID(static_cast<int>(entry.seq));
                ImVec4 pillCol = pal.statusInfo;
                if (entry.kind == GeneratorBlacklistKind::Machine) pillCol = pal.accent;
                else if (entry.kind == GeneratorBlacklistKind::ResourceInput) pillCol = pal.statusWarning;
                drawStatusPill(blacklistKindLabel(entry.kind), pillCol);

                ImGui::SameLine(0.0f, 6.0f);
                ImTextureID iconTex = 0;
                if (entry.kind == GeneratorBlacklistKind::ResourceInput) {
                    if (const Resource* r = pkg.findResource(entry.id)) {
                        iconTex = IconCache::instance().getResourceIcon(m_iconPackageId, *r);
                    }
                } else if (entry.kind == GeneratorBlacklistKind::Machine) {
                    if (const Machine* m = pkg.findMachine(entry.id)) {
                        iconTex = IconCache::instance().getMachineIcon(m_iconPackageId, *m);
                    }
                } else if (entry.kind == GeneratorBlacklistKind::Recipe) {
                    if (const Recipe* r = pkg.findRecipe(entry.id)) {
                        for (const auto& op : r->out) {
                            if (op.res.has_value()) {
                                if (const Resource* res = pkg.findResource(*op.res)) {
                                    iconTex = IconCache::instance().getResourceIcon(m_iconPackageId, *res);
                                    break;
                                }
                            }
                        }
                    }
                }
                if (iconTex != 0) {
                    const ImVec2 p = ImGui::GetCursorScreenPos();
                    const float iy = p.y + (frameH - iconSm) * 0.5f;
                    ImGui::GetWindowDrawList()->AddImage(iconTex, ImVec2(p.x, iy), ImVec2(p.x + iconSm, iy + iconSm));
                    ImGui::Dummy(ImVec2(iconSm, frameH));
                    ImGui::SameLine(0.0f, 6.0f);
                }

                const float restoreW = ImGui::CalcTextSize("Restore").x + 14.0f;
                const float entryMaxW = std::max(44.0f, ImGui::GetContentRegionAvail().x - restoreW - 10.0f);
                const std::string truncEntry = truncateForFontSize(uiFont, fontSize, entry.display_name, entryMaxW);
                ImGui::AlignTextToFramePadding();
                ImGui::TextUnformatted(truncEntry.c_str());
                if (ImGui::IsItemHovered()) {
                    ImGui::SetTooltip("%s (%s)", entry.display_name.c_str(), entry.id.c_str());
                }

                const float rem = ImGui::GetContentRegionAvail().x;
                if (rem > restoreW + 6.0f) {
                    ImGui::SameLine(ImGui::GetCursorPosX() + rem - restoreW);
                } else {
                    ImGui::SameLine();
                }
                if (ImGui::SmallButton("Restore##bl_restore")) {
                    restoreFromGeneratorBlacklist(entry.kind, entry.id);
                }
                ImGui::PopID();
            }
            if (shown == 0) {
                ImGui::TextDisabled("No entries match the active filter.");
            }
        }
        ImGui::EndChild();
    };

    auto drawRightPane = [&](float height) {
        if (!ImGui::BeginChild("##gen_right_pane", ImVec2(0.0f, height), ImGuiChildFlags_None)) {
            ImGui::EndChild();
            return;
        }

        const float paneAvailW = ImGui::GetContentRegionAvail().x;
        const bool compactFooter = (paneAvailW < 410.0f);
        const float footerH = compactFooter
            ? (frameH * 2.0f + ImGui::GetTextLineHeight() + 24.0f)
            : (frameH + ImGui::GetTextLineHeight() + 18.0f);
        if (ImGui::BeginChild("##gen_tabs_area", ImVec2(0.0f, -footerH), ImGuiChildFlags_None)) {
            if (ImGui::BeginTabBar("##gen_right_tabs")) {
                const bool showFit = st.last_result.has_value() &&
                                     st.last_result->status == GeneratorStatus::Success &&
                                     st.last_result->preview_graph != nullptr;
                if (showFit && ImGui::TabItemButton("Fit##gen_fit_btn", ImGuiTabItemFlags_Trailing)) {
                    st.preview_fit_requested = true;
                }
                if (showFit && ImGui::IsItemHovered()) {
                    ImGui::SetTooltip("Fit preview graph to view (or double-click empty preview canvas)");
                }

                if (ImGui::BeginTabItem("Preview Graph###gen_tab_preview")) {
                    drawPreviewCanvasTab();
                    ImGui::EndTabItem();
                }
                if (ImGui::BeginTabItem("Summary###gen_tab_summary")) {
                    drawSummaryTab();
                    ImGui::EndTabItem();
                }
                char blTabLabel[64];
                if (st.req.blacklist.empty()) {
                    std::snprintf(blTabLabel, sizeof(blTabLabel), "Blacklist###gen_tab_blacklist");
                } else {
                    std::snprintf(blTabLabel, sizeof(blTabLabel), "Blacklist (%zu)###gen_tab_blacklist",
                                  st.req.blacklist.size());
                }
                if (ImGui::BeginTabItem(blTabLabel)) {
                    drawBlacklistTab();
                    ImGui::EndTabItem();
                }
                ImGui::EndTabBar();
            }
        }
        ImGui::EndChild();

        ImGui::Separator();

        // Compact status summary line
        {
            ScopedFont mf(mathFont);
            if (isGeneratorBusy()) {
                ImGui::TextColored(pal.accent, "Status: Generating...");
            } else if (!st.last_result.has_value()) {
                ImGui::TextDisabled("Status: Ready");
            } else if (st.last_result->status == GeneratorStatus::Success && st.last_result->preview_graph) {
                const int64_t builtMachines = static_cast<int64_t>(std::llround(st.last_result->total_built_machines));
                const size_t recipeCount = st.last_result->active_recipes.size();
                std::string statusLine =
                    std::to_string(recipeCount) + (recipeCount == 1 ? " recipe · " : " recipes · ") +
                    std::to_string(builtMachines) + " built (" +
                    numfmt::formatNumber(st.last_result->total_machines, m_graph->getDisplayPrecision()) + " eff.)";
                if (st.preview_totals_valid) {
                    for (const auto& sec : st.preview_totals.sections) {
                        if (sec.kind != gamedata::PanelBlockKind::MetricsSummary || !sec.visible) continue;
                        for (const auto& mt : sec.metrics) {
                            if (!mt.has_value) continue;
                            if (const auto* mdef = pkg.findMetric(mt.metric_id)) {
                                statusLine += " · " + formatMetricValueString(
                                    *mdef, mt.split_sign ? mt.net_sum : mt.value, *st.last_result->preview_graph);
                                break;
                            }
                        }
                        break;
                    }
                }
                char timeBuf[48];
                std::snprintf(timeBuf, sizeof(timeBuf), " · Solved in %.1f ms", st.last_result->stats.total_time_ms);
                statusLine += timeBuf;
                const auto milpSt = st.last_result->stats.milp_status;
                const float warnReserveW = (milpSt == GeneratorMilpStatus::FeasibleTimeLimit ||
                                            milpSt == GeneratorMilpStatus::FallbackToLp)
                    ? 100.0f
                    : 0.0f;
                const std::string truncStatus = truncateForFontSize(
                    mathFont, fontSize, statusLine, std::max(80.0f, ImGui::GetContentRegionAvail().x - warnReserveW));
                ImGui::TextDisabled("%s", truncStatus.c_str());
                if (ImGui::IsItemHovered()) {
                    const auto& sr = *st.last_result;
                    const auto& gs = sr.stats;
                    ImGui::BeginTooltip();
                    ImGui::Text("%s", statusLine.c_str());
                    ImGui::Separator();
                    if (gs.milp_status != GeneratorMilpStatus::Skipped && !gs.milp_solver_name.empty()) {
                        ImGui::Text("Solver: %s (%s)", gs.milp_solver_name.c_str(), milpStatusDisplayLabel(gs.milp_status));
                    } else {
                        ImGui::Text("Solver: %s", milpStatusDisplayLabel(gs.milp_status));
                    }
                    if (sr.primary_overhead_pct > 0.01) {
                        ImGui::Text("Simplicity overhead: +%.2f%% vs. LP optimum", sr.primary_overhead_pct);
                    }
                    ImGui::Text("Cone: %zu / %zu recipes%s · %zu candidates",
                                gs.final_cone_recipes, gs.total_pack_recipes,
                                gs.large_cone_mode ? " (large-cone)" : "",
                                gs.evaluated_candidates);
                    ImGui::TextDisabled("Timings: prune %.1f · eval %.1f · LP %.1f · MILP %.1f · layout %.1f ms",
                                        gs.prune_time_ms, gs.eval_time_ms, gs.lp_time_ms,
                                        gs.milp_time_ms, gs.layout_time_ms);
                    ImGui::TextDisabled("WYSIWYG verified: %s", sr.wysiwyg_verified ? "Yes" : "No");
                    ImGui::EndTooltip();
                }

                if (milpSt == GeneratorMilpStatus::FeasibleTimeLimit) {
                    ImGui::SameLine(0.0f, 6.0f);
                    ImGui::TextColored(pal.statusWarning, "(time-limited)");
                    if (ImGui::IsItemHovered()) {
                        ImGui::SetTooltip(
                            "Discrete MILP (%s) reached its %d ms time limit and returned the best feasible factory found.\n"
                            "You can raise MILP Time Limit under Advanced Weights & Solver if needed.",
                            st.last_result->stats.milp_solver_name.c_str(),
                            st.req.milp_time_limit_ms);
                    }
                } else if (milpSt == GeneratorMilpStatus::FallbackToLp) {
                    ImGui::SameLine(0.0f, 6.0f);
                    ImGui::TextColored(pal.statusWarning, "(LP fallback)");
                    if (ImGui::IsItemHovered()) {
                        ImGui::SetTooltip(
                            "Discrete MILP did not find a feasible integer solution within the time limit; showing the continuous LP result.");
                    }
                }
            } else if (st.last_result->status == GeneratorStatus::Infeasible) {
                ImGui::TextColored(pal.statusError, "Status: Infeasible (Tier %d)", st.last_result->infeasibility.tier);
            } else {
                ImGui::TextColored(pal.statusWarning, "Status: %s",
                                   st.last_result->error_message.empty()
                                       ? generatorStatusToString(st.last_result->status)
                                       : st.last_result->error_message.c_str());
            }
        }

        // Placement controls: Wrap as Subgraph · Stamp with Cursor · Place (G6)
        ImGui::Checkbox("Wrap as Subgraph##gen_wrap_sg", &st.wrap_as_subgraph);
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Wrap generated line into a smart-named Subgraph Card with replaceable proxy pins.");
        }
        ImGui::SameLine();
        ImGui::Checkbox(compactFooter ? "Stamp##gen_stamp_cur" : "Stamp with Cursor##gen_stamp_cur", &st.stamp_with_cursor);
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Show a translucent ghost on the canvas cursor; click to stamp (Shift+Click for multiple, Esc/RMB to cancel).");
        }

        const bool hasFeasiblePreview =
            st.last_result.has_value() &&
            st.last_result->status == GeneratorStatus::Success &&
            st.last_result->preview_graph != nullptr &&
            !st.last_result->preview_graph->getNodes().empty();

        float placeBtnW = st.stamp_active ? 116.0f : 104.0f;
        if (compactFooter) {
            placeBtnW = -1.0f;
        } else {
            ImGui::SameLine();
            const float rem = ImGui::GetContentRegionAvail().x;
            if (rem > placeBtnW) {
                ImGui::SetCursorPosX(ImGui::GetCursorPosX() + rem - placeBtnW);
            }
        }

        if (st.stamp_active) {
            ImGui::PushStyleColor(ImGuiCol_Button, pal.statusWarning);
            ImGui::PushStyleColor(ImGuiCol_Text, ui_icons::contrastingTextColor(pal.statusWarning));
            if (ImGui::Button("Cancel Stamp##gen_cancel_stamp", ImVec2(placeBtnW, 0.0f))) {
                cancelGeneratorStamp();
            }
            ImGui::PopStyleColor(2);
        } else {
            ImGui::BeginDisabled(!hasFeasiblePreview);
            ImGui::PushStyleColor(ImGuiCol_Button, pal.accent);
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, pal.accentHover);
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, pal.accentActive);
            ImGui::PushStyleColor(ImGuiCol_Text, ui_icons::contrastingTextColor(pal.accent));
            if (ImGui::Button(st.stamp_with_cursor ? "Stamp...##gen_place_btn" : "Place ->##gen_place_btn",
                              ImVec2(placeBtnW, 0.0f))) {
                if (st.stamp_with_cursor) {
                    startGeneratorStamp(st.wrap_as_subgraph);
                } else {
                    placeGeneratedPreview();
                }
            }
            ImGui::PopStyleColor(4);
            ImGui::EndDisabled();
        }

        ImGui::EndChild();
    };

    // Responsive 2-column layout (wide) vs stacked vertical layout (narrow)
    const ImVec2 avail = ImGui::GetContentRegionAvail();
    if (avail.x >= 560.0f) {
        const float minLeft = 240.0f;
        const float maxLeft = std::max(minLeft, avail.x - 280.0f);
        st.config_pane_width = std::clamp(st.config_pane_width, minLeft, maxLeft);

        drawConfigPane(st.config_pane_width, avail.y);

        ImGui::SameLine(0.0f, 0.0f);
        ImGui::InvisibleButton("##gen_splitter", ImVec2(6.0f, avail.y));
        const bool vSplitHov = ImGui::IsItemHovered() || ImGui::IsItemActive();
        if (vSplitHov) {
            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
        }
        if (ImDrawList* dl = ImGui::GetWindowDrawList()) {
            const ImVec2 sMin = ImGui::GetItemRectMin();
            const ImVec2 sMax = ImGui::GetItemRectMax();
            const float midX = (sMin.x + sMax.x) * 0.5f;
            dl->AddLine(ImVec2(midX, sMin.y + 8.0f), ImVec2(midX, sMax.y - 8.0f),
                        toU32Alpha(vSplitHov ? pal.accent : pal.border, vSplitHov ? 0.9f : 0.6f),
                        vSplitHov ? 2.0f : 1.0f);
        }
        if (ImGui::IsItemActive()) {
            st.config_pane_width = std::clamp(st.config_pane_width + ImGui::GetIO().MouseDelta.x, minLeft, maxLeft);
        }
        ImGui::SameLine(0.0f, 0.0f);

        drawRightPane(avail.y);
    } else {
        const float splitterH = 6.0f;
        const float usableH = std::max(320.0f, avail.y - splitterH);
        const float minTop = 160.0f;
        const float maxTop = std::max(minTop, usableH - 160.0f);
        float topH = std::clamp(usableH * st.stacked_config_ratio, minTop, maxTop);
        drawConfigPane(0.0f, topH);

        ImGui::InvisibleButton("##gen_hsplitter", ImVec2(-1.0f, splitterH));
        const bool hSplitHov = ImGui::IsItemHovered() || ImGui::IsItemActive();
        if (hSplitHov) {
            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeNS);
        }
        if (ImDrawList* dl = ImGui::GetWindowDrawList()) {
            const ImVec2 sMin = ImGui::GetItemRectMin();
            const ImVec2 sMax = ImGui::GetItemRectMax();
            const float midY = (sMin.y + sMax.y) * 0.5f;
            dl->AddLine(ImVec2(sMin.x + 8.0f, midY), ImVec2(sMax.x - 8.0f, midY),
                        toU32Alpha(hSplitHov ? pal.accent : pal.border, hSplitHov ? 0.9f : 0.6f),
                        hSplitHov ? 2.0f : 1.0f);
        }
        if (ImGui::IsItemActive() && usableH > 1.0f) {
            topH = std::clamp(topH + ImGui::GetIO().MouseDelta.y, minTop, maxTop);
            st.stacked_config_ratio = std::clamp(topH / usableH, 0.2f, 0.8f);
        }

        drawRightPane(std::max(140.0f, avail.y - topH - splitterH));
    }

    drawResourcePickerPopup();

    // Saved Machine Blacklist Presets Popup (per pack, keyed by game.id)
    if (st.open_blacklist_presets_popup) {
        ImGui::OpenPopup("##gen_blacklist_presets_popup");
        st.open_blacklist_presets_popup = false;
    }
    ImGui::SetNextWindowSizeConstraints(ImVec2(380.0f, 180.0f), ImVec2(560.0f, 520.0f));
    if (ImGui::BeginPopup("##gen_blacklist_presets_popup")) {
        const std::string packTitle = pkg.game.name.empty() ? pkg.game.id : pkg.game.name;
        const std::vector<std::string> curDisabledMachines = getCurrentGeneratorBlacklistedMachines();
        const auto presetsCopy = SettingsManager::instance().getGeneratorBlacklistPresets(pkg.game.id);

        ImGui::TextColored(pal.accent, "Machine Blacklist Presets");
        ImGui::SameLine();
        ImGui::TextDisabled("(%s)", packTitle.c_str());
        ImGui::Separator();

        // Save current disabled machines as a named preset
        if (curDisabledMachines.empty()) {
            ImGui::TextDisabled("Current: 0 disabled machines (disable machines first to save a preset).");
        } else {
            ImGui::TextDisabled("Current: %zu disabled %s",
                                curDisabledMachines.size(),
                                curDisabledMachines.size() == 1 ? "machine" : "machines");
        }

        if (st.preset_name_focus) {
            ImGui::SetKeyboardFocusHere();
            st.preset_name_focus = false;
        }
        const std::string typedNameLower = toLowerAsciiLocal(st.preset_name_buf);
        bool matchesExistingName = false;
        if (!typedNameLower.empty()) {
            for (const auto& p : presetsCopy) {
                if (toLowerAsciiLocal(p.name) == typedNameLower) {
                    matchesExistingName = true;
                    break;
                }
            }
        }
        const bool hasNonSpaceName = std::any_of(
            st.preset_name_buf, st.preset_name_buf + std::strlen(st.preset_name_buf),
            [](char ch) { return !std::isspace(static_cast<unsigned char>(ch)); });
        const bool canSavePreset = !curDisabledMachines.empty() && hasNonSpaceName && !pkg.game.id.empty();

        ImGui::SetNextItemWidth(250.0f);
        const bool enterSave = ImGui::InputTextWithHint(
            "##gen_preset_name", "Preset name (e.g. EV Standard)...",
            st.preset_name_buf, sizeof(st.preset_name_buf),
            ImGuiInputTextFlags_EnterReturnsTrue);
        if (ImGui::IsKeyPressed(ImGuiKey_Escape)) {
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine(0.0f, 6.0f);
        ImGui::BeginDisabled(!canSavePreset);
        const bool clickSave = ImGui::Button(matchesExistingName ? "Overwrite##gen_psave" : "Save##gen_psave",
                                             ImVec2(88.0f, 0.0f));
        ImGui::EndDisabled();
        if ((enterSave || clickSave) && canSavePreset) {
            const std::string savedName(st.preset_name_buf);
            if (saveGeneratorMachineBlacklistPreset(savedName, /*persist=*/true)) {
                NotificationManager::instance().addToast(
                    "Blacklist Preset Saved",
                    "Saved '" + savedName + "' (" + std::to_string(curDisabledMachines.size()) + " machines)",
                    NotificationType::Success,
                    3.0f);
                st.preset_name_buf[0] = '\0';
            }
        }

        ImGui::Spacing();
        ImGui::Separator();

        if (presetsCopy.empty()) {
            ImGui::TextDisabled("No saved presets for this pack yet.");
        } else {
            const float listH = std::min(240.0f, std::max(72.0f, static_cast<float>(presetsCopy.size()) * (frameH + 6.0f) + 8.0f));
            if (ImGui::BeginChild("##gen_presets_list", ImVec2(364.0f, listH), ImGuiChildFlags_None)) {
                for (size_t pi = 0; pi < presetsCopy.size(); ++pi) {
                    const auto& p = presetsCopy[pi];
                    ImGui::PushID(static_cast<int>(pi));

                    std::vector<std::string> resolvedMids;
                    resolvedMids.reserve(p.machine_ids.size());
                    for (const auto& mid : p.machine_ids) {
                        const std::string r = pkg.resolveMachineId(mid);
                        if (pkg.findMachine(r)) resolvedMids.push_back(r);
                    }
                    std::sort(resolvedMids.begin(), resolvedMids.end());
                    resolvedMids.erase(std::unique(resolvedMids.begin(), resolvedMids.end()), resolvedMids.end());
                    const bool isActiveMatch = !curDisabledMachines.empty() && (resolvedMids == curDisabledMachines);

                    ImGui::AlignTextToFramePadding();
                    if (isActiveMatch) {
                        ImGui::TextColored(pal.accent, "%s", p.name.c_str());
                    } else {
                        ImGui::TextUnformatted(p.name.c_str());
                    }
                    ImGui::SameLine(0.0f, 4.0f);
                    ImGui::TextDisabled("(%zu)", p.machine_ids.size());
                    if (ImGui::IsItemHovered() && !p.machine_ids.empty()) {
                        std::string tip;
                        const size_t showN = std::min<size_t>(p.machine_ids.size(), 15);
                        for (size_t mi = 0; mi < showN; ++mi) {
                            const std::string r = pkg.resolveMachineId(p.machine_ids[mi]);
                            const Machine* m = pkg.findMachine(r);
                            tip += ((m && !m->name.empty()) ? m->name : r);
                            if (mi + 1 < showN) tip += "\n";
                        }
                        if (p.machine_ids.size() > showN) {
                            tip += "\n... +" + std::to_string(p.machine_ids.size() - showN) + " more";
                        }
                        ImGui::SetTooltip("%s", tip.c_str());
                    }

                    const float applyW = ImGui::CalcTextSize("Apply").x + 12.0f;
                    const float mergeW = ImGui::CalcTextSize("+").x + 12.0f;
                    const float updW = ImGui::CalcTextSize("Update").x + 12.0f;
                    const float delW = frameH;
                    const float rightW = applyW + mergeW + updW + delW + 16.0f;
                    const float rem = ImGui::GetContentRegionAvail().x;
                    if (rem > rightW) {
                        ImGui::SameLine(ImGui::GetCursorPosX() + rem - rightW);
                    } else {
                        ImGui::SameLine();
                    }

                    if (ImGui::SmallButton("Apply##p_apply")) {
                        applyGeneratorMachineBlacklistPreset(p.name, /*merge=*/false);
                        ImGui::CloseCurrentPopup();
                    }
                    if (ImGui::IsItemHovered()) {
                        ImGui::SetTooltip("Replace current disabled machines with '%s'", p.name.c_str());
                    }
                    ImGui::SameLine(0.0f, 4.0f);
                    if (ImGui::SmallButton("+##p_merge")) {
                        applyGeneratorMachineBlacklistPreset(p.name, /*merge=*/true);
                        ImGui::CloseCurrentPopup();
                    }
                    if (ImGui::IsItemHovered()) {
                        ImGui::SetTooltip("Merge '%s' into current disabled machines (keeps existing)", p.name.c_str());
                    }
                    ImGui::SameLine(0.0f, 4.0f);
                    ImGui::BeginDisabled(curDisabledMachines.empty() || isActiveMatch);
                    if (ImGui::SmallButton("Update##p_upd")) {
                        saveGeneratorMachineBlacklistPreset(p.name, /*persist=*/true);
                    }
                    ImGui::EndDisabled();
                    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                        ImGui::SetTooltip("Overwrite '%s' with the currently disabled machines", p.name.c_str());
                    }
                    ImGui::SameLine(0.0f, 4.0f);
                    if (ui_icons::closeIconButton("##p_del", frameH, toU32Alpha(pal.textMuted))) {
                        deleteGeneratorMachineBlacklistPreset(p.name, /*persist=*/true);
                    }
                    if (ImGui::IsItemHovered()) {
                        ImGui::SetTooltip("Delete preset '%s'", p.name.c_str());
                    }
                    ImGui::PopID();
                }
            }
            ImGui::EndChild();
        }
        ImGui::EndPopup();
    }

    st.in_panel_draw = false;
    const bool wantRegen = st.pending_draw_regen || (requestMutated && st.auto_regenerate);
    st.pending_draw_regen = false;

    if (wantRegen && hasValidGeneratorTargetsAndAnchors(st.req)) {
        triggerGeneratorRegenerate(/*synchronous=*/false);
    } else if (requestMutated && st.req.targets.empty()) {
        cancelGenerator();
        st.clearStamp();
        st.last_result.reset();
        st.preview_totals_valid = false;
        st.invalidatePreviewCache();
    }
}
