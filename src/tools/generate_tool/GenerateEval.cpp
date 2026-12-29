#include "tools/generate_tool/GenerateCliInternal.h"

#include <absl/time/clock.h>
#include <absl/time/time.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <map>
#include <queue>
#include <random>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

#include "common/FilesystemUtils.h"
#include "core/data/GameDataLoader.h"
#include "core/data/NodeEvaluator.h"
#include "core/graph/FactoryGraph.h"
#include "core/graph/FactorySolver.h"

namespace generate_tool::detail {
namespace {

using json = nlohmann::json;

constexpr double kRateEps = 1e-9;

std::map<std::string, size_t> collectTierHistogram(
    const gamedata::GamePackage& pkg,
    const FactoryGraph& graph,
    const gamedata::ResolvedGlobals& globals) {
    std::map<std::string, size_t> hist;
    for (const Node& node : graph.getNodes()) {
        if (node.isVirtualTerminal() || node.machine_count <= kRateEps) continue;
        const gamedata::Machine* mach = pkg.findMachine(node.machine_key);
        const gamedata::Profile* prof = mach ? pkg.findProfile(mach->profile) : nullptr;
        if (prof == nullptr) continue;
        for (const std::string& pid : prof->params) {
            const gamedata::ParameterDef* pdef = pkg.findParameter(pid);
            if (!pdef || pdef->type != gamedata::ParameterType::Enum) continue;
            if (!isPackAutoTierEnumParam(pkg, *pdef, globals)) continue;
            auto pit = node.params.find(pid);
            if (pit != node.params.end() && pit->second.isString()) {
                ++hist[pit->second.asString()];
            }
        }
    }
    return hist;
}

std::string formatTierHistogram(const std::map<std::string, size_t>& hist) {
    if (hist.empty()) return "-";
    std::ostringstream oss;
    bool first = true;
    for (const auto& [k, v] : hist) {
        if (!first) oss << ",";
        first = false;
        oss << k << ":" << v;
    }
    return oss.str();
}

std::filesystem::path resolveSuitePackPath(
    const std::string& packField,
    const std::string& packsDir,
    const std::filesystem::path& suiteDir) {
    auto checkCandidate = [](const std::filesystem::path& p) -> std::optional<std::filesystem::path> {
        std::error_code ec;
        if (std::filesystem::is_regular_file(p, ec)) return p;
        if (std::filesystem::is_directory(p, ec) && std::filesystem::is_regular_file(p / "game.json", ec)) {
            return p / "game.json";
        }
        return std::nullopt;
    };

    const std::filesystem::path raw = pathFromUtf8(packField);
    if (auto found = checkCandidate(raw)) return *found;

    if (!packsDir.empty()) {
        if (auto found = checkCandidate(pathFromUtf8(packsDir) / raw)) return *found;
    }
    if (auto found = checkCandidate(std::filesystem::path("build/bin/game_data") / raw)) return *found;
    if (auto found = checkCandidate(std::filesystem::path("build-release/bin/game_data") / raw)) return *found;
    if (auto found = checkCandidate(std::filesystem::path("../factory-planner-packs/packs") / raw)) return *found;
    if (!suiteDir.empty()) {
        if (auto found = checkCandidate(suiteDir / raw)) return *found;
    }
    return resolvePackManifestPath(packField);
}

std::string makeGlobalsCacheKey(const std::vector<std::string>& globals) {
    std::vector<std::string> sorted = globals;
    std::sort(sorted.begin(), sorted.end());
    std::ostringstream oss;
    for (const auto& g : sorted) {
        oss << g << ";";
    }
    return oss.str();
}

void appendKeyValueListFromJson(const json& obj, std::vector<std::string>& out) {
    if (obj.is_array()) {
        for (const auto& item : obj) {
            if (item.is_string()) out.push_back(item.get<std::string>());
        }
    } else if (obj.is_object()) {
        for (auto it = obj.begin(); it != obj.end(); ++it) {
            std::string valStr;
            if (it.value().is_string()) {
                valStr = it.value().get<std::string>();
            } else {
                valStr = it.value().dump();
            }
            out.push_back(it.key() + "=" + valStr);
        }
    }
}

std::string formatPctDelta(double cur, double base) {
    if (!std::isfinite(cur) || !std::isfinite(base)) return "n/a";
    if (std::abs(base) < 1e-12) {
        if (std::abs(cur) < 1e-12) return "0%";
        return "+inf%";
    }
    const double pct = ((cur - base) / std::abs(base)) * 100.0;
    std::ostringstream oss;
    if (pct > 0.05) oss << "+";
    oss << std::fixed << std::setprecision(1) << pct << "%";
    return oss.str();
}

} // namespace

// ============================================================================
// Mode 1: --inspect-project <file.fpp> --pack <path>
// ============================================================================

int runInspectProject(const Args& args, std::ostream& out, std::ostream& err) {
    const std::filesystem::path manifestPath = resolvePackManifestPath(args.pack_path);
    std::shared_ptr<gamedata::GamePackage> pkg;
    double loadMs = 0.0;
    if (!loadPackWithTiming(manifestPath, pkg, loadMs, err)) {
        return 2;
    }

    const std::filesystem::path fppPath = pathFromUtf8(args.inspect_project_path);
    std::ifstream ifs(fppPath, std::ios::binary);
    if (!ifs) {
        err << "Error: cannot open project file '" << pathToUtf8(fppPath) << "'\n";
        return 2;
    }
    json projJson;
    try {
        ifs >> projJson;
    } catch (const std::exception& e) {
        err << "Error: failed to parse JSON in '" << pathToUtf8(fppPath) << "': " << e.what() << "\n";
        return 2;
    }

    const json& graphData = projJson.contains("graph_data") ? projJson["graph_data"] : projJson;
    FactoryGraph graph(pkg);
    if (!graph.deserialize(graphData, pkg)) {
        err << "Error: failed to deserialize FactoryGraph from '" << pathToUtf8(fppPath) << "'\n";
        return 2;
    }

    FactorySolver solver;
    const auto solveRes = solver.solve(graph);
    const bool solveOk = (solveRes.status == FactorySolver::SolverResultStatus::SUCCESS);

    std::unordered_set<uint64_t> connectedPorts;
    for (const Connection& conn : graph.getConnections()) {
        connectedPorts.insert(conn.from_port);
        connectedPorts.insert(conn.to_port);
    }

    const gamedata::RateUnit dispUnit = pkg->units.default_rate;
    const auto& totals = solver.getTotals();
    const auto tierHist = collectTierHistogram(*pkg, graph, graph.getResolvedGlobals());

    size_t activeRecipes = 0;
    size_t tinyNodes = 0;
    double totalMachines = 0.0;
    double totalBuiltMachines = 0.0;
    std::map<std::string, double> inputsByRes;
    std::map<std::string, double> targetsByRes;
    std::map<std::string, double> excessByRes;

    struct ActiveInfo {
        std::string recipe_id;
        std::string machine_id;
        double machines = 0.0;
        double built = 0.0;
        double crafts = 0.0;
    };
    std::vector<ActiveInfo> activeList;

    for (const Node& node : graph.getNodes()) {
        if (node.kind == NodeKind::ResourceSource) {
            for (uint64_t pid : node.output_ports) {
                if (const Port* p = graph.getPort(pid); p && p->rate > kRateEps) {
                    const std::string& rid = !p->resource_key.empty() ? p->resource_key : node.virtual_resource_key;
                    inputsByRes[rid] += p->rate;
                }
            }
            continue;
        }
        if (node.kind == NodeKind::ResourceSink) {
            for (uint64_t pid : node.input_ports) {
                if (const Port* p = graph.getPort(pid); p && p->rate > kRateEps) {
                    const std::string& rid = !p->resource_key.empty() ? p->resource_key : node.virtual_resource_key;
                    if (p->user_constraint >= 0.0) {
                        targetsByRes[rid] += p->rate;
                    } else {
                        excessByRes[rid] += p->rate;
                    }
                }
            }
            continue;
        }
        if (node.isVirtualTerminal()) continue;

        if (node.machine_count > kRateEps) {
            ++activeRecipes;
            if (node.machine_count < 1e-3) ++tinyNodes;
            const double built = std::ceil(std::max(0.0, node.machine_count - 1e-6));
            totalMachines += node.machine_count;
            totalBuiltMachines += built;
            activeList.push_back(ActiveInfo{
                node.selected_recipe_key, node.machine_key, node.machine_count, built, node.crafts
            });
        }

        for (uint64_t pid : node.input_ports) {
            const Port* p = graph.getPort(pid);
            if (!p || !p->active || p->resource_key.empty()) continue;
            if (connectedPorts.count(pid) == 0 && p->rate > kRateEps) {
                inputsByRes[p->resource_key] += p->rate;
            }
        }
        for (uint64_t pid : node.output_ports) {
            const Port* p = graph.getPort(pid);
            if (!p || !p->active || p->resource_key.empty()) continue;
            if (p->user_constraint >= 0.0 && connectedPorts.count(pid) == 0 && p->rate > kRateEps) {
                targetsByRes[p->resource_key] += p->rate;
            } else if (p->excess_rate > kRateEps) {
                excessByRes[p->resource_key] += p->excess_rate;
            } else if (connectedPorts.count(pid) == 0 && p->rate > kRateEps) {
                excessByRes[p->resource_key] += p->rate;
            }
        }
    }

    std::sort(activeList.begin(), activeList.end(), [](const ActiveInfo& a, const ActiveInfo& b) {
        if (a.machines != b.machines) return a.machines > b.machines;
        return a.recipe_id < b.recipe_id;
    });

    if (args.json_output) {
        json j;
        j["project_path"] = pathToUtf8(fppPath);
        j["pack"] = {{"id", pkg->game.id}, {"data_version", pkg->game.data_version}, {"load_time_ms", loadMs}};
        j["solver_status"] = solver.getLastSolverStatus();
        j["solve_ok"] = solveOk;
        j["total_nodes"] = graph.getNodes().size();
        j["active_recipes"] = activeRecipes;
        j["total_machines"] = totalMachines;
        j["total_built_machines"] = totalBuiltMachines;
        j["tiny_nodes_lt_1e3"] = tinyNodes;
        j["tier_histogram"] = tierHist;
        j["metrics"] = metricsToJson(*pkg, totals);

        auto mapToRateArr = [&](const std::map<std::string, double>& mp) {
            json arr = json::array();
            for (const auto& [rid, rate] : mp) {
                arr.push_back({
                    {"resource_id", rid},
                    {"rate_per_s", rate},
                    {"display_rate", toDisplayRate(*pkg, rid, rate, dispUnit)}
                });
            }
            return arr;
        };
        j["targets"] = mapToRateArr(targetsByRes);
        j["inputs"] = mapToRateArr(inputsByRes);
        j["excess"] = mapToRateArr(excessByRes);

        json actArr = json::array();
        for (const auto& a : activeList) {
            actArr.push_back({
                {"recipe_id", a.recipe_id},
                {"machine_id", a.machine_id},
                {"crafts_per_s", a.crafts},
                {"machine_count", a.machines},
                {"built_machines", a.built}
            });
        }
        j["active_recipe_list"] = std::move(actArr);
        out << j.dump(2) << "\n";
    } else {
        out << "Project: " << pathToUtf8(fppPath) << "\n";
        out << "Pack: " << pkg->game.id << " (" << pkg->game.data_version << ", load=" << formatDouble(loadMs, 1) << " ms)\n";
        out << "Solver: " << solver.getLastSolverStatus()
            << " | active_recipes=" << activeRecipes
            << " | built=" << static_cast<int64_t>(std::llround(totalBuiltMachines))
            << " (" << formatDouble(totalMachines, 3) << " eff)"
            << " | tiny=" << tinyNodes
            << " | tiers=" << formatTierHistogram(tierHist) << "\n";
        if (!totals.empty()) {
            out << "Metrics:";
            bool first = true;
            for (const auto& mt : totals) {
                if (!mt.has_value) continue;
                if (!first) out << " |";
                first = false;
                const auto* mdef = pkg->findMetric(mt.metric_id);
                const std::string lbl = (mdef && !mdef->label.empty()) ? mdef->label : mt.metric_id;
                const std::string unit = mdef ? mdef->unit : std::string{};
                out << " " << lbl << "=" << formatDouble(mt.split_sign ? mt.net_sum : mt.value, 2);
                if (!unit.empty()) out << " " << unit;
            }
            out << "\n";
        }
        if (!targetsByRes.empty()) {
            out << "\nTargets (" << targetsByRes.size() << "):\n";
            for (const auto& [rid, r] : targetsByRes) {
                out << "  " << rid << ": " << formatDouble(toDisplayRate(*pkg, rid, r, dispUnit), 4)
                    << rateSuffixFor(*pkg, rid, dispUnit) << "\n";
            }
        }
        if (!inputsByRes.empty()) {
            out << "\nInputs (" << inputsByRes.size() << "):\n";
            for (const auto& [rid, r] : inputsByRes) {
                out << "  " << rid << ": " << formatDouble(toDisplayRate(*pkg, rid, r, dispUnit), 4)
                    << rateSuffixFor(*pkg, rid, dispUnit) << "\n";
            }
        }
        if (!excessByRes.empty()) {
            out << "\nOutputs / Excess (" << excessByRes.size() << "):\n";
            for (const auto& [rid, r] : excessByRes) {
                out << "  " << rid << ": " << formatDouble(toDisplayRate(*pkg, rid, r, dispUnit), 4)
                    << rateSuffixFor(*pkg, rid, dispUnit) << "\n";
            }
        }
    }

    return solveOk ? 0 : 1;
}

// ============================================================================
// Mode 2: --eval <suite.json> [--packs-dir] [--baseline] [--out] [--only]
// ============================================================================

int runEvalSuite(const Args& args, std::ostream& out, std::ostream& err) {
    const std::filesystem::path suitePath = pathFromUtf8(args.eval_suite_path);
    std::ifstream ifs(suitePath, std::ios::binary);
    if (!ifs) {
        err << "Error: cannot open eval suite '" << pathToUtf8(suitePath) << "'\n";
        return 2;
    }
    json suiteJson;
    try {
        ifs >> suiteJson;
    } catch (const std::exception& e) {
        err << "Error: failed to parse eval suite JSON '" << pathToUtf8(suitePath) << "': " << e.what() << "\n";
        return 2;
    }
    if (!suiteJson.is_object() || !suiteJson.contains("scenarios") || !suiteJson["scenarios"].is_array()) {
        err << "Error: eval suite JSON must contain a 'scenarios' array\n";
        return 2;
    }

    // Optional baseline report for side-by-side comparison
    std::unordered_map<std::string, json> baselineById;
    if (!args.baseline_path.empty()) {
        std::ifstream bifs(pathFromUtf8(args.baseline_path), std::ios::binary);
        if (!bifs) {
            err << "Error: cannot open baseline report '" << args.baseline_path << "'\n";
            return 2;
        }
        try {
            json baseJson;
            bifs >> baseJson;
            if (baseJson.contains("scenarios") && baseJson["scenarios"].is_array()) {
                for (const auto& sc : baseJson["scenarios"]) {
                    if (sc.is_object() && sc.contains("id") && sc["id"].is_string()) {
                        baselineById[sc["id"].get<std::string>()] = sc;
                    }
                }
            }
        } catch (const std::exception& e) {
            err << "Error: failed to parse baseline JSON: " << e.what() << "\n";
            return 2;
        }
    }

    struct CachedPack {
        std::shared_ptr<gamedata::GamePackage> pkg;
        double load_ms = 0.0;
    };
    struct CachedIndex {
        std::unordered_map<std::string, gamedata::ParamValue> stored_globals;
        gamedata::ResolvedGlobals resolved_globals;
        CatalogIncidenceIndex index;
    };

    std::unordered_map<std::string, CachedPack> packCache;
    std::unordered_map<std::string, CachedIndex> indexCache;

    const std::filesystem::path suiteDir = suitePath.parent_path();
    const absl::Time tSuiteStart = absl::Now();

    json reportScenarios = json::array();
    size_t passedCount = 0;
    size_t failedCount = 0;
    size_t skippedCount = 0;
    size_t improvedCount = 0;
    size_t regressedCount = 0;
    size_t totalNodes = 0;
    size_t totalTinyNodes = 0;
    size_t fallbackToLpCount = 0;
    double sumPruneMs = 0.0;
    double sumEvalMs = 0.0;
    double sumLpMs = 0.0;
    double sumMilpMs = 0.0;
    double sumSynthMs = 0.0;

    size_t matchedBaselineCount = 0;
    size_t curMatchedNodes = 0;
    size_t baseMatchedNodes = 0;
    size_t curMatchedTiny = 0;
    size_t baseMatchedTiny = 0;
    size_t curMatchedFallback = 0;
    size_t baseMatchedFallback = 0;
    double curMatchedLpMs = 0.0;
    double baseMatchedLpMs = 0.0;
    double curMatchedMilpMs = 0.0;
    double baseMatchedMilpMs = 0.0;
    double curMatchedEvalMs = 0.0;
    double baseMatchedEvalMs = 0.0;
    double curMatchedSynthMs = 0.0;
    double baseMatchedSynthMs = 0.0;
    bool hasStageTimingsInBaseline = false;

    if (!args.json_output) {
        out << "Eval Suite: " << pathToUtf8(suitePath);
        if (!args.baseline_path.empty()) out << " (baseline: " << args.baseline_path << ")";
        out << "\n";
        out << std::left << std::setw(34) << "Scenario"
            << std::setw(8) << "Result"
            << std::right << std::setw(6) << "Nodes"
            << std::setw(7) << "Built"
            << std::setw(12) << "Power"
            << std::setw(12) << "PrimRaw"
            << std::setw(8) << "InUse"
            << std::setw(5) << "Ex"
            << std::setw(8) << "TimeMs";
        if (!baselineById.empty()) {
            out << std::setw(10) << "dPower"
                << std::setw(10) << "dRaw"
                << std::setw(8) << "dBuilt";
        }
        out << "  Tiers / Notes\n";
        out << std::string(baselineById.empty() ? 116 : 144, '-') << "\n";
    }

    for (const auto& sc : suiteJson["scenarios"]) {
        if (!sc.is_object() || !sc.contains("id") || !sc["id"].is_string()) {
            err << "Error: scenario entry missing string 'id'\n";
            return 2;
        }
        const std::string scId = sc["id"].get<std::string>();
        if (!args.eval_only.empty() && scId.find(args.eval_only) == std::string::npos) {
            continue;
        }

        const std::string packField = sc.value("pack", std::string{});
        const std::filesystem::path manifestPath = resolveSuitePackPath(packField, args.packs_dir, suiteDir);
        std::error_code ec;
        if (!std::filesystem::is_regular_file(manifestPath, ec)) {
            ++skippedCount;
            json rec = {
                {"id", scId},
                {"pack", packField},
                {"skipped", true},
                {"skip_reason", "pack not found: " + pathToUtf8(manifestPath)}
            };
            reportScenarios.push_back(std::move(rec));
            if (!args.json_output) {
                out << std::left << std::setw(34) << scId.substr(0, 33)
                    << std::setw(8) << "SKIP" << "  (pack not found: " << packField << ")\n";
            }
            continue;
        }

        const std::string canonManifest = pathToUtf8(std::filesystem::weakly_canonical(manifestPath, ec));
        auto packIt = packCache.find(canonManifest);
        if (packIt == packCache.end()) {
            CachedPack cp;
            if (!loadPackWithTiming(manifestPath, cp.pkg, cp.load_ms, err)) {
                return 2;
            }
            packIt = packCache.emplace(canonManifest, std::move(cp)).first;
        }
        auto pkg = packIt->second.pkg;

        // Build per-scenario Args
        Args scArgs;
        scArgs.pack_path = canonManifest;
        scArgs.strict = sc.value("strict", false);
        scArgs.objective = sc.value("objective", std::string("balanced"));
        scArgs.byproduct = sc.value("byproduct", std::string("allow"));
        scArgs.include_extractors = sc.value("include_extractors", false);
        scArgs.no_sinks = sc.value("no_sinks", false);
        scArgs.no_milp = sc.value("no_milp", false);
        scArgs.no_auto_enum = sc.value("no_auto_enum", false);
        scArgs.no_dup_loops = sc.value("avoid_duplication_loops", false);
        if (sc.contains("simplicity_tol_pct") && sc["simplicity_tol_pct"].is_number()) {
            scArgs.simplicity_tol_pct = sc["simplicity_tol_pct"].get<double>();
        }
        if (sc.contains("milp_timeout_ms") && sc["milp_timeout_ms"].is_number_integer()) {
            scArgs.milp_timeout_ms = sc["milp_timeout_ms"].get<int>();
        }
        if (sc.contains("targets") && sc["targets"].is_array()) {
            for (const auto& t : sc["targets"]) scArgs.targets.push_back(t.get<std::string>());
        }
        if (sc.contains("inputs") && sc["inputs"].is_array()) {
            for (const auto& inp : sc["inputs"]) scArgs.inputs.push_back(inp.get<std::string>());
        }
        if (sc.contains("globals")) appendKeyValueListFromJson(sc["globals"], scArgs.globals);
        if (sc.contains("filters")) appendKeyValueListFromJson(sc["filters"], scArgs.filters);
        if (sc.contains("params")) appendKeyValueListFromJson(sc["params"], scArgs.params);
        if (sc.contains("blacklist_recipes") && sc["blacklist_recipes"].is_array()) {
            for (const auto& r : sc["blacklist_recipes"]) scArgs.blacklist_recipes.push_back(r.get<std::string>());
        }
        if (sc.contains("blacklist_machines") && sc["blacklist_machines"].is_array()) {
            for (const auto& m : sc["blacklist_machines"]) scArgs.blacklist_machines.push_back(m.get<std::string>());
        }
        if (sc.contains("blacklist_inputs") && sc["blacklist_inputs"].is_array()) {
            for (const auto& i : sc["blacklist_inputs"]) scArgs.blacklist_inputs.push_back(i.get<std::string>());
        }
        if (sc.contains("forbid_excess") && sc["forbid_excess"].is_array()) {
            for (const auto& f : sc["forbid_excess"]) scArgs.forbid_excess_resources.push_back(f.get<std::string>());
        }

        const std::string idxKey = canonManifest + "|" + makeGlobalsCacheKey(scArgs.globals);
        auto idxIt = indexCache.find(idxKey);
        if (idxIt == indexCache.end()) {
            CachedIndex ci;
            if (!resolveGlobalsFromSpecs(*pkg, scArgs.globals, ci.stored_globals, ci.resolved_globals, err)) {
                err << "  (in scenario '" << scId << "')\n";
                return 2;
            }
            ci.index = CatalogIncidenceIndex::build(*pkg, ci.resolved_globals, 1);
            idxIt = indexCache.emplace(idxKey, std::move(ci)).first;
        }
        const auto& cachedIdx = idxIt->second;

        GeneratorRequest req;
        if (!buildGeneratorRequestFromArgs(*pkg, scArgs, cachedIdx.resolved_globals, req, err)) {
            err << "  (in scenario '" << scId << "')\n";
            return 2;
        }

        const GeneratorResult genRes = ProductionGenerator::generate(
            pkg, req, cachedIdx.index, cachedIdx.resolved_globals, {}, &cachedIdx.stored_globals);

        const size_t tinyNodes = countTinyActiveNodes(genRes, 1e-3);
        const size_t ghostNodes = countTinyActiveNodes(genRes, 1e-7);
        std::string powerUnit;
        const auto powerOpt = findMetricValue(genRes.total_metrics, "power", pkg.get(), &powerUnit);
        const double powerVal = powerOpt.value_or(0.0);

        std::map<std::string, double> usedInputsMap;
        for (const auto& ui : genRes.used_inputs) {
            usedInputsMap[ui.resource_id] = ui.rate_per_s;
        }
        std::map<std::string, double> producedTargetsMap;
        for (const auto& pt : genRes.produced_targets) {
            producedTargetsMap[pt.resource_id] = pt.rate_per_s;
        }

        // Track listed input utilization (for Strict / ready-input respect axis)
        size_t listedEnabledTotal = 0;
        size_t listedEnabledUsed = 0;
        for (const auto& inp : req.inputs) {
            if (!inp.enabled) continue;
            ++listedEnabledTotal;
            auto uit = usedInputsMap.find(inp.resource_id);
            if (uit != usedInputsMap.end() && uit->second > kRateEps) {
                ++listedEnabledUsed;
            }
        }

        // Primary input metric (sum of scenario's explicit primary_inputs; '-' when omitted so
        // cross-unit alphabetical fallbacks never produce false % deltas).
        std::vector<std::string> primaryInputIds;
        if (sc.contains("primary_inputs") && sc["primary_inputs"].is_array()) {
            for (const auto& pi : sc["primary_inputs"]) {
                primaryInputIds.push_back(pkg->resolveResourceId(pi.get<std::string>()));
            }
        }
        double primaryRawRate = 0.0;
        const bool hasPrimaryInputs = !primaryInputIds.empty();
        std::string primaryRawLabel = "-";
        if (hasPrimaryInputs) {
            for (const auto& pid : primaryInputIds) {
                auto uit = usedInputsMap.find(pid);
                if (uit != usedInputsMap.end()) primaryRawRate += uit->second;
            }
            primaryRawLabel = formatDouble(primaryRawRate, 3);
        }

        std::map<std::string, size_t> tierHist;
        if (genRes.preview_graph) {
            tierHist = collectTierHistogram(*pkg, *genRes.preview_graph, cachedIdx.resolved_globals);
        }

        // Evaluate hard assertions
        std::vector<std::string> failures;
        const json assertions = sc.contains("assertions") && sc["assertions"].is_object()
            ? sc["assertions"] : json::object();
        const std::string expectStatus = assertions.value("expect_status", std::string("SUCCESS"));
        const std::string actualStatus = generatorStatusToString(genRes.status);
        if (actualStatus != expectStatus) {
            failures.push_back("status=" + actualStatus + " (expected " + expectStatus + ")");
        }
        if (genRes.status == GeneratorStatus::Success) {
            const double maxWyErr = assertions.value("max_wysiwyg_err", 1e-4);
            if (!genRes.wysiwyg_verified || genRes.wysiwyg_max_rel_error > maxWyErr) {
                failures.push_back("wysiwyg_err=" + formatDouble(genRes.wysiwyg_max_rel_error, 6));
            }
            const size_t maxGhost = assertions.value("max_ghost_nodes", static_cast<size_t>(0));
            if (ghostNodes > maxGhost) {
                failures.push_back("ghost_nodes=" + std::to_string(ghostNodes));
            }
            if (assertions.contains("max_tiny_nodes") && assertions["max_tiny_nodes"].is_number_unsigned()) {
                const size_t maxTiny = assertions["max_tiny_nodes"].get<size_t>();
                if (tinyNodes > maxTiny) {
                    failures.push_back("tiny_nodes=" + std::to_string(tinyNodes));
                }
            }
            if (assertions.contains("max_power") && assertions["max_power"].is_number()) {
                const double mp = assertions["max_power"].get<double>();
                if (powerVal > mp) {
                    failures.push_back("power=" + formatDouble(powerVal, 1) + " > " + formatDouble(mp, 1));
                }
            }
            if (assertions.contains("max_built_machines") && assertions["max_built_machines"].is_number()) {
                const double mb = assertions["max_built_machines"].get<double>();
                if (genRes.total_built_machines > mb) {
                    failures.push_back("built=" + formatDouble(genRes.total_built_machines, 0) + " > " + formatDouble(mb, 0));
                }
            }
            if (assertions.contains("max_excess_count") && assertions["max_excess_count"].is_number_unsigned()) {
                const size_t me = assertions["max_excess_count"].get<size_t>();
                if (genRes.excess_byproducts.size() > me) {
                    failures.push_back("excess=" + std::to_string(genRes.excess_byproducts.size()) + " > " + std::to_string(me));
                }
            }
            if (assertions.contains("max_input_rates") && assertions["max_input_rates"].is_object()) {
                for (auto it = assertions["max_input_rates"].begin(); it != assertions["max_input_rates"].end(); ++it) {
                    const std::string rid = pkg->resolveResourceId(it.key());
                    const double lim = it.value().get<double>();
                    const double got = usedInputsMap.count(rid) ? usedInputsMap[rid] : 0.0;
                    if (got > lim) {
                        failures.push_back("input " + rid + "=" + formatDouble(got, 4) + " > " + formatDouble(lim, 4));
                    }
                }
            }
            if (assertions.contains("min_target_rates") && assertions["min_target_rates"].is_object()) {
                for (auto it = assertions["min_target_rates"].begin(); it != assertions["min_target_rates"].end(); ++it) {
                    const std::string rid = pkg->resolveResourceId(it.key());
                    const double minRate = it.value().get<double>();
                    const double got = producedTargetsMap.count(rid) ? producedTargetsMap[rid] : 0.0;
                    if (got + 1e-6 < minRate) {
                        failures.push_back("target " + rid + "=" + formatDouble(got, 4) + " < " + formatDouble(minRate, 4));
                    }
                }
            }
            if (assertions.contains("must_use_inputs") && assertions["must_use_inputs"].is_array()) {
                for (const auto& item : assertions["must_use_inputs"]) {
                    const std::string rid = pkg->resolveResourceId(item.get<std::string>());
                    const double got = usedInputsMap.count(rid) ? usedInputsMap[rid] : 0.0;
                    if (got <= kRateEps) {
                        failures.push_back("unused_listed_input:" + rid);
                    }
                }
            }
            if (assertions.contains("forbid_inputs") && assertions["forbid_inputs"].is_array()) {
                for (const auto& item : assertions["forbid_inputs"]) {
                    const std::string rid = pkg->resolveResourceId(item.get<std::string>());
                    const double got = usedInputsMap.count(rid) ? usedInputsMap[rid] : 0.0;
                    if (got > kRateEps) {
                        failures.push_back("forbidden_input_used:" + rid);
                    }
                }
            }
        }

        const bool passed = failures.empty();
        if (passed) ++passedCount;
        else ++failedCount;

        totalNodes += genRes.active_recipes.size();
        totalTinyNodes += tinyNodes;
        const bool isFallbackToLp = (genRes.stats.milp_status == GeneratorMilpStatus::FallbackToLp);
        if (isFallbackToLp) ++fallbackToLpCount;
        sumPruneMs += genRes.stats.prune_time_ms;
        sumEvalMs += genRes.stats.eval_time_ms;
        sumLpMs += genRes.stats.lp_time_ms;
        sumMilpMs += genRes.stats.milp_time_ms;
        sumSynthMs += genRes.stats.synthesize_time_ms;

        // Baseline comparison
        std::string dPowerStr = "-";
        std::string dRawStr = "-";
        std::string dBuiltStr = "-";
        if (auto bit = baselineById.find(scId); bit != baselineById.end() && !bit->second.value("skipped", false)) {
            const json& b = bit->second;
            ++matchedBaselineCount;
            curMatchedNodes += genRes.active_recipes.size();
            baseMatchedNodes += b.value("active_recipes", static_cast<size_t>(0));
            curMatchedTiny += tinyNodes;
            baseMatchedTiny += b.value("tiny_nodes_lt_1e3", static_cast<size_t>(0));
            curMatchedFallback += isFallbackToLp ? 1 : 0;
            baseMatchedFallback += (b.value("milp_status", std::string{}) == "FALLBACK_TO_LP") ? 1 : 0;

            if (b.contains("lp_time_ms") && b["lp_time_ms"].is_number()) {
                hasStageTimingsInBaseline = true;
                curMatchedLpMs += genRes.stats.lp_time_ms;
                baseMatchedLpMs += b.value("lp_time_ms", 0.0);
                curMatchedMilpMs += genRes.stats.milp_time_ms;
                baseMatchedMilpMs += b.value("milp_time_ms", 0.0);
                curMatchedEvalMs += genRes.stats.eval_time_ms;
                baseMatchedEvalMs += b.value("eval_time_ms", 0.0);
                curMatchedSynthMs += genRes.stats.synthesize_time_ms;
                baseMatchedSynthMs += b.value("synthesize_time_ms", 0.0);
            }

            const double bPower = b.value("power", 0.0);
            const double bRaw = b.value("primary_raw_rate", 0.0);
            const bool baseHasPrimary = b.value("has_primary_inputs", hasPrimaryInputs);
            const double bBuilt = b.value("total_built_machines", 0.0);
            dPowerStr = formatPctDelta(powerVal, bPower);
            dRawStr = (hasPrimaryInputs && baseHasPrimary) ? formatPctDelta(primaryRawRate, bRaw) : "-";
            const int64_t db = static_cast<int64_t>(std::llround(genRes.total_built_machines - bBuilt));
            dBuiltStr = (db > 0 ? "+" : "") + std::to_string(db);

            const bool powerBetter = (bPower > 1e-6 && powerVal < bPower * 0.95);
            const bool powerWorse = (bPower > 1e-6 && powerVal > bPower * 1.10);
            const bool rawBetter = (hasPrimaryInputs && baseHasPrimary && bRaw > 1e-9 && primaryRawRate < bRaw * 0.95);
            const bool rawWorse = (hasPrimaryInputs && baseHasPrimary && bRaw > 1e-9 && primaryRawRate > bRaw * 1.05);
            if ((powerBetter || rawBetter) && !powerWorse && !rawWorse) ++improvedCount;
            else if (powerWorse || rawWorse) ++regressedCount;
        }

        json excessMap = json::object();
        for (const auto& ex : genRes.excess_byproducts) {
            excessMap[ex.resource_id] = ex.rate_per_s;
        }

        json scRec = {
            {"id", scId},
            {"pack", packField},
            {"passed", passed},
            {"skipped", false},
            {"status", actualStatus},
            {"milp_status", generatorMilpStatusToString(genRes.stats.milp_status)},
            {"active_recipes", genRes.active_recipes.size()},
            {"total_built_machines", genRes.total_built_machines},
            {"total_machines", genRes.total_machines},
            {"tiny_nodes_lt_1e3", tinyNodes},
            {"ghost_nodes_lt_1e7", ghostNodes},
            {"power", powerVal},
            {"power_unit", powerUnit},
            {"primary_raw_rate", primaryRawRate},
            {"has_primary_inputs", hasPrimaryInputs},
            {"listed_inputs_used", listedEnabledUsed},
            {"listed_inputs_total", listedEnabledTotal},
            {"excess_count", genRes.excess_byproducts.size()},
            {"wysiwyg_verified", genRes.wysiwyg_verified},
            {"wysiwyg_max_rel_error", genRes.wysiwyg_max_rel_error},
            {"prune_time_ms", genRes.stats.prune_time_ms},
            {"eval_time_ms", genRes.stats.eval_time_ms},
            {"lp_time_ms", genRes.stats.lp_time_ms},
            {"milp_time_ms", genRes.stats.milp_time_ms},
            {"synthesize_time_ms", genRes.stats.synthesize_time_ms},
            {"layout_time_ms", genRes.stats.layout_time_ms},
            {"total_time_ms", genRes.stats.total_time_ms},
            {"tier_histogram", tierHist},
            {"produced_targets", producedTargetsMap},
            {"used_inputs", usedInputsMap},
            {"excess_byproducts", excessMap},
            {"metrics", metricsToJson(*pkg, genRes.total_metrics)},
            {"failures", failures}
        };
        reportScenarios.push_back(std::move(scRec));

        if (!args.json_output) {
            const std::string inUseStr = listedEnabledTotal > 0
                ? (std::to_string(listedEnabledUsed) + "/" + std::to_string(listedEnabledTotal))
                : std::to_string(genRes.used_inputs.size());
            const std::string pwrStr = powerOpt.has_value()
                ? (formatDouble(powerVal, 1) + (powerUnit.empty() ? "" : (" " + powerUnit)))
                : "-";
            out << std::left << std::setw(34) << scId.substr(0, 33)
                << std::setw(8) << (passed ? "PASS" : "FAIL")
                << std::right << std::setw(6) << genRes.active_recipes.size()
                << std::setw(7) << static_cast<int64_t>(std::llround(genRes.total_built_machines))
                << std::setw(12) << pwrStr.substr(0, 11)
                << std::setw(12) << primaryRawLabel.substr(0, 11)
                << std::setw(8) << inUseStr
                << std::setw(5) << genRes.excess_byproducts.size()
                << std::setw(8) << formatDouble(genRes.stats.total_time_ms, 0);
            if (!baselineById.empty()) {
                out << std::setw(10) << dPowerStr
                    << std::setw(10) << dRawStr
                    << std::setw(8) << dBuiltStr;
            }
            out << "  " << formatTierHistogram(tierHist);
            if (!failures.empty()) {
                out << "  [";
                for (size_t fi = 0; fi < failures.size(); ++fi) {
                    if (fi > 0) out << "; ";
                    out << failures[fi];
                }
                out << "]";
            }
            out << "\n";
        }
    }

    const double totalWallMs = absl::ToDoubleMilliseconds(absl::Now() - tSuiteStart);

    json fullReport = {
        {"suite", pathToUtf8(suitePath)},
        {"passed", passedCount},
        {"failed", failedCount},
        {"skipped", skippedCount},
        {"improved_vs_baseline", improvedCount},
        {"regressed_vs_baseline", regressedCount},
        {"total_nodes", totalNodes},
        {"tiny_nodes_lt_1e3", totalTinyNodes},
        {"fallback_to_lp", fallbackToLpCount},
        {"stage_time_ms", {
            {"prune", sumPruneMs},
            {"eval", sumEvalMs},
            {"lp", sumLpMs},
            {"milp", sumMilpMs},
            {"synth", sumSynthMs}
        }},
        {"wall_time_ms", totalWallMs},
        {"scenarios", reportScenarios}
    };
    if (matchedBaselineCount > 0) {
        fullReport["baseline_deltas"] = {
            {"matched_scenarios", matchedBaselineCount},
            {"total_nodes_delta", static_cast<int64_t>(curMatchedNodes) - static_cast<int64_t>(baseMatchedNodes)},
            {"tiny_nodes_delta", static_cast<int64_t>(curMatchedTiny) - static_cast<int64_t>(baseMatchedTiny)},
            {"fallback_to_lp_delta", static_cast<int64_t>(curMatchedFallback) - static_cast<int64_t>(baseMatchedFallback)},
            {"lp_time_ms_delta", curMatchedLpMs - baseMatchedLpMs},
            {"milp_time_ms_delta", curMatchedMilpMs - baseMatchedMilpMs},
            {"eval_time_ms_delta", curMatchedEvalMs - baseMatchedEvalMs},
            {"synth_time_ms_delta", curMatchedSynthMs - baseMatchedSynthMs}
        };
    }

    if (!args.out_path.empty()) {
        std::string writeErr;
        if (!writeJsonAtomic(pathFromUtf8(args.out_path), fullReport, writeErr)) {
            err << "Error: " << writeErr << "\n";
            return 2;
        }
    }

    if (args.json_output) {
        out << fullReport.dump(2) << "\n";
    } else {
        auto formatSignedInt = [](int64_t d) -> std::string {
            return (d >= 0 ? "+" : "") + std::to_string(d);
        };
        auto formatSignedMs = [](double d) -> std::string {
            std::ostringstream oss;
            if (d >= 0.0) oss << "+";
            oss << std::fixed << std::setprecision(1) << d << "ms";
            return oss.str();
        };
        out << std::string(baselineById.empty() ? 116 : 144, '-') << "\n";
        out << "Eval Summary: " << passedCount << " passed, " << failedCount << " failed, "
            << skippedCount << " skipped | wall=" << formatDouble(totalWallMs / 1000.0, 2) << " s";
        if (!baselineById.empty()) {
            out << " | vs baseline: " << improvedCount << " improved, " << regressedCount << " regressed";
        }
        out << "\n";
        out << "Totals: total_nodes=" << totalNodes;
        if (matchedBaselineCount > 0) {
            out << " (" << formatSignedInt(static_cast<int64_t>(curMatchedNodes) - static_cast<int64_t>(baseMatchedNodes)) << ")";
        }
        out << " | tiny_nodes_lt_1e3=" << totalTinyNodes;
        if (matchedBaselineCount > 0) {
            out << " (" << formatSignedInt(static_cast<int64_t>(curMatchedTiny) - static_cast<int64_t>(baseMatchedTiny)) << ")";
        }
        out << " | FALLBACK_TO_LP=" << fallbackToLpCount;
        if (matchedBaselineCount > 0) {
            out << " (" << formatSignedInt(static_cast<int64_t>(curMatchedFallback) - static_cast<int64_t>(baseMatchedFallback)) << ")";
        }
        out << "\n";
        out << "Stage Timings (sum): lp=" << formatDouble(sumLpMs, 1) << "ms";
        if (hasStageTimingsInBaseline) {
            out << " (" << formatSignedMs(curMatchedLpMs - baseMatchedLpMs) << ")";
        }
        out << " | milp=" << formatDouble(sumMilpMs, 1) << "ms";
        if (hasStageTimingsInBaseline) {
            out << " (" << formatSignedMs(curMatchedMilpMs - baseMatchedMilpMs) << ")";
        }
        out << " | eval=" << formatDouble(sumEvalMs, 1) << "ms";
        if (hasStageTimingsInBaseline) {
            out << " (" << formatSignedMs(curMatchedEvalMs - baseMatchedEvalMs) << ")";
        }
        out << " | synth=" << formatDouble(sumSynthMs, 1) << "ms";
        if (hasStageTimingsInBaseline) {
            out << " (" << formatSignedMs(curMatchedSynthMs - baseMatchedSynthMs) << ")";
        }
        out << "\n";
        if (!args.out_path.empty()) {
            out << "Saved report: " << args.out_path << "\n";
        }
    }

    return (failedCount == 0) ? 0 : 1;
}

// ============================================================================
// Mode 3: --fuzz <N> --pack <path> [--seed <S>] (UVM-Style Invariant Smoke)
// ============================================================================

int runFuzzMode(const Args& args, std::ostream& out, std::ostream& err) {
    const std::filesystem::path manifestPath = resolvePackManifestPath(args.pack_path);
    std::shared_ptr<gamedata::GamePackage> pkg;
    double loadMs = 0.0;
    if (!loadPackWithTiming(manifestPath, pkg, loadMs, err)) {
        return 2;
    }

    std::unordered_map<std::string, gamedata::ParamValue> storedGlobals;
    gamedata::ResolvedGlobals resolvedGlobals;
    if (!resolveGlobalsFromSpecs(*pkg, args.globals, storedGlobals, resolvedGlobals, err)) {
        return 2;
    }

    const CatalogIncidenceIndex index = CatalogIncidenceIndex::build(*pkg, resolvedGlobals, 1);
    const auto& vis = index.entityVisibility();

    // Collect candidate craftable non-raw, non-rate-invariant targets
    std::vector<uint32_t> candidateTargets;
    candidateTargets.reserve(pkg->resources.size() / 2);
    for (uint32_t i = 0; i < pkg->resources.size(); ++i) {
        if (index.isNaturalRaw(i) || index.isRateInvariant(i)) continue;
        bool hasVisibleProducer = false;
        for (uint32_t rIdx : index.producersOf(i)) {
            if (!index.isExtractorRecipe(rIdx) && vis.isRecipeVisible(rIdx)) {
                hasVisibleProducer = true;
                break;
            }
        }
        if (hasVisibleProducer) {
            candidateTargets.push_back(i);
        }
    }
    if (candidateTargets.empty()) {
        err << "Error: no craftable candidate targets found in pack '" << pkg->game.id << "'\n";
        return 2;
    }

    const bool packHasPower = index.primaryPowerMetricId().has_value();
    const int nCases = *args.fuzz_count;
    std::mt19937_64 rng(args.fuzz_seed);

    auto collectStrictSeedInputs = [&](uint32_t targetIdx) -> std::vector<std::string> {
        // Shallow backward BFS (depth <= 4) to pick a plausible set of strict boundary inputs
        std::unordered_set<uint32_t> visitedRes;
        std::queue<std::pair<uint32_t, int>> q;
        q.push({targetIdx, 0});
        visitedRes.insert(targetIdx);
        std::vector<uint32_t> leafOrRaw;
        while (!q.empty() && leafOrRaw.size() < 12) {
            auto [resIdx, depth] = q.front();
            q.pop();
            if (resIdx != targetIdx && (index.isNaturalRaw(resIdx) || depth >= 3)) {
                leafOrRaw.push_back(resIdx);
                continue;
            }
            const auto& prods = index.producersOf(resIdx);
            size_t tried = 0;
            for (uint32_t rIdx : prods) {
                if (!vis.isRecipeVisible(rIdx) || index.isExtractorRecipe(rIdx)) continue;
                for (const auto& ip : pkg->recipes[rIdx].in) {
                    if (!ip.res.has_value()) continue;
                    auto it = pkg->resource_index.find(*ip.res);
                    if (it == pkg->resource_index.end()) continue;
                    const uint32_t inIdx = static_cast<uint32_t>(it->second);
                    if (visitedRes.insert(inIdx).second) {
                        q.push({inIdx, depth + 1});
                    }
                }
                if (++tried >= 2) break;
            }
        }
        std::vector<std::string> ids;
        for (uint32_t idx : leafOrRaw) {
            ids.push_back(pkg->resources[idx].id);
        }
        return ids;
    };

    auto priorityToCliSuffix = [](GeneratorInputPriority p) -> const char* {
        switch (p) {
            case GeneratorInputPriority::Free:     return "free";
            case GeneratorInputPriority::Abundant: return "abundant";
            case GeneratorInputPriority::Normal:   return "normal";
            case GeneratorInputPriority::Scarce:   return "scarce";
            case GeneratorInputPriority::Precious: return "precious";
        }
        return "normal";
    };

    auto pickCoProductTargetIdx = [&](uint32_t primaryIdx) -> std::optional<uint32_t> {
        if (candidateTargets.size() < 2) return std::nullopt;
        // Prefer a sibling co-product output from a visible multi-output producer of primaryIdx
        // (or one of its immediate backward inputs).
        std::vector<uint32_t> seeds = {primaryIdx};
        for (uint32_t rIdx : index.producersOf(primaryIdx)) {
            if (!vis.isRecipeVisible(rIdx) || index.isExtractorRecipe(rIdx)) continue;
            if (pkg->recipes[rIdx].out.size() >= 2) {
                for (const auto& op : pkg->recipes[rIdx].out) {
                    if (!op.res.has_value()) continue;
                    auto it = pkg->resource_index.find(*op.res);
                    if (it == pkg->resource_index.end()) continue;
                    const uint32_t oIdx = static_cast<uint32_t>(it->second);
                    if (oIdx != primaryIdx && !index.isRateInvariant(oIdx)) {
                        return oIdx;
                    }
                }
            }
            for (const auto& ip : pkg->recipes[rIdx].in) {
                if (!ip.res.has_value()) continue;
                auto it = pkg->resource_index.find(*ip.res);
                if (it != pkg->resource_index.end() && seeds.size() < 5) {
                    seeds.push_back(static_cast<uint32_t>(it->second));
                }
            }
        }
        for (size_t si = 1; si < seeds.size(); ++si) {
            for (uint32_t rIdx : index.producersOf(seeds[si])) {
                if (!vis.isRecipeVisible(rIdx) || index.isExtractorRecipe(rIdx)) continue;
                if (pkg->recipes[rIdx].out.size() < 2) continue;
                for (const auto& op : pkg->recipes[rIdx].out) {
                    if (!op.res.has_value()) continue;
                    auto it = pkg->resource_index.find(*op.res);
                    if (it == pkg->resource_index.end()) continue;
                    const uint32_t oIdx = static_cast<uint32_t>(it->second);
                    if (oIdx != primaryIdx && !index.isRateInvariant(oIdx)) {
                        return oIdx;
                    }
                }
            }
        }
        for (size_t attempt = 0; attempt < 8; ++attempt) {
            const uint32_t alt = candidateTargets[rng() % candidateTargets.size()];
            if (alt != primaryIdx) return alt;
        }
        return std::nullopt;
    };

    const absl::Time tFuzzStart = absl::Now();
    size_t feasibleCount = 0;
    size_t infeasibleCount = 0;
    size_t invariantFailureCount = 0;
    double maxTimeMs = 0.0;
    std::vector<double> solveTimes;
    solveTimes.reserve(static_cast<size_t>(nCases));

    json caseRecords = json::array();

    for (int ci = 0; ci < nCases; ++ci) {
        const uint32_t targetIdx = candidateTargets[rng() % candidateTargets.size()];
        const gamedata::Resource& targetRes = pkg->resources[targetIdx];
        const bool isFluid = (targetRes.kind != "item");
        static constexpr double kItemRates[] = {0.25, 1.0, 4.0};
        static constexpr double kFluidRates[] = {100.0, 500.0, 1000.0};
        const double ratePerS = isFluid ? kFluidRates[rng() % 3] : kItemRates[rng() % 3];

        // Target regime selection: ~70% fixed, ~18% mixed Fixed+CoProduct (Regime A),
        // ~12% input-capped Auto-only (Regime B).
        const uint64_t regimeRoll = rng() % 100;
        std::string regime = "fixed";
        if (regimeRoll >= 88) {
            regime = "coprod_regime_b";
        } else if (regimeRoll >= 70) {
            regime = "coprod_regime_a";
        }

        const uint64_t modeRoll = rng() % 100;
        bool strictMode = (regime == "coprod_regime_b") ? true : (modeRoll >= 75);

        const uint64_t bypRoll = rng() % 100;
        const GeneratorByproductPolicy bypPolicy =
            (bypRoll < 65) ? GeneratorByproductPolicy::AllowWithPenalty
            : (bypRoll < 85 ? GeneratorByproductPolicy::MinimizeStrict
                            : GeneratorByproductPolicy::ForbidExcess);
        const char* bypStr =
            (bypPolicy == GeneratorByproductPolicy::AllowWithPenalty) ? "allow"
            : (bypPolicy == GeneratorByproductPolicy::MinimizeStrict ? "strict" : "forbid");

        const uint64_t objRoll = rng() % 100;
        GeneratorObjectiveKind objKind = GeneratorObjectiveKind::Balanced;
        std::string objStr = "balanced";
        std::string objMetricId;
        if (objRoll >= 90 && packHasPower) {
            objKind = GeneratorObjectiveKind::MinimizeMetric;
            objMetricId = *index.primaryPowerMetricId();
            objStr = "metric:" + objMetricId;
        } else if (objRoll >= 80) {
            objKind = GeneratorObjectiveKind::MinimizeMachines;
            objStr = "machines";
        } else if (objRoll >= 65) {
            objKind = GeneratorObjectiveKind::MinimizeRawInputs;
            objStr = "raw";
        }

        const uint64_t prioRoll = rng() % 100;
        const bool wantPriorityShift = (prioRoll < 25);
        const uint64_t dupRoll = rng() % 100;

        std::vector<std::string> strictInputIds;
        if (strictMode) {
            strictInputIds = collectStrictSeedInputs(targetIdx);
            if (regime == "coprod_regime_b" && strictInputIds.empty()) {
                // Avoid intentionally invalid auto-only request without finite input cap
                regime = "fixed";
            }
        }

        std::optional<uint32_t> coProdTargetIdx;
        if (regime == "coprod_regime_a") {
            coProdTargetIdx = pickCoProductTargetIdx(targetIdx);
            if (!coProdTargetIdx.has_value()) {
                regime = "fixed";
            }
        }

        const bool avoidDupLoops = (!strictMode && dupRoll < 20);

        GeneratorRequest req;
        req.auto_raw_inputs = !strictMode;
        req.avoid_duplication_loops = avoidDupLoops;
        req.objective = objKind;
        req.objective_metric_id = objMetricId;
        req.byproduct_policy = bypPolicy;
        req.milp_time_limit_ms = args.milp_timeout_ms.value_or(800);
        req.display_rate_unit = pkg->units.default_rate;

        if (regime == "coprod_regime_b") {
            GeneratorTargetSpec tspec;
            tspec.resource_id = targetRes.id;
            tspec.rate_expr = "";
            tspec.rate_unit = gamedata::RateUnit::PerSecond;
            tspec.canonical_rate_per_s = 0.0;
            tspec.mode = GeneratorTargetMode::CoProduct;
            req.targets.push_back(std::move(tspec));
        } else {
            req.targets.push_back(GeneratorTargetSpec{
                targetRes.id, formatDouble(ratePerS, 4), gamedata::RateUnit::PerSecond, ratePerS,
                GeneratorTargetMode::Fixed
            });
            if (regime == "coprod_regime_a" && coProdTargetIdx.has_value()) {
                GeneratorTargetSpec coSpec;
                coSpec.resource_id = pkg->resources[*coProdTargetIdx].id;
                coSpec.rate_expr = "";
                coSpec.rate_unit = gamedata::RateUnit::PerSecond;
                coSpec.canonical_rate_per_s = 0.0;
                coSpec.mode = GeneratorTargetMode::CoProduct;
                req.targets.push_back(std::move(coSpec));
            }
        }

        std::unordered_set<std::string> allowedStrictSet;
        std::unordered_map<std::string, double> finiteCaps;
        static constexpr double kCapItemRates[] = {1.0, 4.0, 10.0};
        static constexpr double kCapFluidRates[] = {100.0, 500.0, 1000.0};
        if (strictMode) {
            for (const auto& iid : strictInputIds) {
                GeneratorInputSpec ispec;
                ispec.resource_id = iid;
                ispec.enabled = true;
                if (regime == "coprod_regime_b") {
                    const gamedata::Resource* ires = pkg->findResource(iid);
                    const bool inpFluid = (ires != nullptr && ires->kind != "item");
                    const double cap = inpFluid ? kCapFluidRates[rng() % 3] : kCapItemRates[rng() % 3];
                    ispec.unlimited = false;
                    ispec.limit_expr = formatDouble(cap, 4);
                    ispec.limit_unit = gamedata::RateUnit::PerSecond;
                    ispec.canonical_limit_per_s = cap;
                    finiteCaps[iid] = cap;
                } else {
                    ispec.unlimited = true;
                }
                req.inputs.push_back(std::move(ispec));
                allowedStrictSet.insert(iid);
            }
        }

        bool hasPriorityShift = false;
        if (wantPriorityShift) {
            static constexpr GeneratorInputPriority kShiftedPrios[] = {
                GeneratorInputPriority::Free,
                GeneratorInputPriority::Abundant,
                GeneratorInputPriority::Scarce,
                GeneratorInputPriority::Precious
            };
            if (req.inputs.empty() && !index.naturalRawResources().empty()) {
                const auto& raws = index.naturalRawResources();
                const uint32_t rawIdx = raws[rng() % raws.size()];
                GeneratorInputSpec ispec;
                ispec.resource_id = pkg->resources[rawIdx].id;
                ispec.enabled = true;
                ispec.unlimited = true;
                req.inputs.push_back(std::move(ispec));
            }
            if (!req.inputs.empty()) {
                const size_t nShift = std::min<size_t>(req.inputs.size(), 1 + (rng() % 2));
                for (size_t si = 0; si < nShift; ++si) {
                    const size_t pos = rng() % req.inputs.size();
                    req.inputs[pos].priority = kShiftedPrios[rng() % 4];
                    hasPriorityShift = true;
                }
            }
        }

        const GeneratorResult genRes = ProductionGenerator::generate(
            pkg, req, index, resolvedGlobals, {}, &storedGlobals);

        solveTimes.push_back(genRes.stats.total_time_ms);
        maxTimeMs = std::max(maxTimeMs, genRes.stats.total_time_ms);

        std::vector<std::string> violations;
        if (genRes.status == GeneratorStatus::Error || genRes.status == GeneratorStatus::InvalidRequest) {
            violations.push_back(std::string("unexpected_status=") + generatorStatusToString(genRes.status) +
                                 " (" + genRes.error_message + ")");
        } else if (genRes.status == GeneratorStatus::Infeasible) {
            ++infeasibleCount;
        } else if (genRes.status == GeneratorStatus::Success) {
            ++feasibleCount;
            if (!std::isfinite(genRes.total_machines) || genRes.total_machines < -1e-9 ||
                !std::isfinite(genRes.total_built_machines) || genRes.total_built_machines < -1e-9) {
                violations.push_back("non_finite_or_negative_machine_totals");
            }
            for (const auto& mt : genRes.total_metrics) {
                if (mt.has_value && !std::isfinite(mt.value)) {
                    violations.push_back("non_finite_metric:" + mt.metric_id);
                }
            }
            for (const auto& ui : genRes.used_inputs) {
                if (!std::isfinite(ui.rate_per_s) || ui.rate_per_s < -1e-9) {
                    violations.push_back("invalid_used_input:" + ui.resource_id);
                }
            }
            for (const auto& pt : genRes.produced_targets) {
                if (!std::isfinite(pt.rate_per_s) || pt.rate_per_s < -1e-9) {
                    violations.push_back("invalid_produced_target:" + pt.resource_id);
                }
            }
            for (const auto& ex : genRes.excess_byproducts) {
                if (!std::isfinite(ex.rate_per_s) || ex.rate_per_s < -1e-9) {
                    violations.push_back("invalid_excess:" + ex.resource_id);
                }
            }
            if (!genRes.wysiwyg_verified || genRes.wysiwyg_max_rel_error > 1e-4) {
                violations.push_back("wysiwyg_mismatch:err=" + formatDouble(genRes.wysiwyg_max_rel_error, 6));
            }
            const size_t ghost = countTinyActiveNodes(genRes, 1e-9);
            if (ghost > 0) {
                violations.push_back("ghost_nodes_lt_1e9=" + std::to_string(ghost));
            }
            if (strictMode) {
                for (const auto& ui : genRes.used_inputs) {
                    if (ui.rate_per_s > kRateEps && allowedStrictSet.count(ui.resource_id) == 0) {
                        violations.push_back("strict_input_leak:" + ui.resource_id);
                    }
                }
            }
            for (const auto& ui : genRes.used_inputs) {
                auto cit = finiteCaps.find(ui.resource_id);
                if (cit != finiteCaps.end() && ui.rate_per_s > cit->second * (1.0 + 1e-3) + 1e-6) {
                    violations.push_back("input_cap_exceeded:" + ui.resource_id + "=" +
                                         formatDouble(ui.rate_per_s, 4) + ">" + formatDouble(cit->second, 4));
                }
            }
            if (bypPolicy == GeneratorByproductPolicy::ForbidExcess && !genRes.excess_byproducts.empty()) {
                violations.push_back("forbid_excess_leaked:" + std::to_string(genRes.excess_byproducts.size()));
            }
            for (const auto& tspec : req.targets) {
                if (tspec.mode == GeneratorTargetMode::Fixed) {
                    double achieved = 0.0;
                    for (const auto& pt : genRes.produced_targets) {
                        if (pt.resource_id == tspec.resource_id) achieved += pt.rate_per_s;
                    }
                    if (std::abs(achieved - tspec.canonical_rate_per_s) >
                        1e-3 * std::max(1.0, tspec.canonical_rate_per_s)) {
                        violations.push_back("target_rate_mismatch:" + tspec.resource_id + "=" +
                                             formatDouble(achieved, 4) + " vs " +
                                             formatDouble(tspec.canonical_rate_per_s, 4));
                    }
                } else {
                    for (const auto& ex : genRes.excess_byproducts) {
                        if (ex.resource_id == tspec.resource_id && ex.rate_per_s > kRateEps) {
                            violations.push_back("coproduct_in_excess:" + tspec.resource_id);
                        }
                    }
                }
            }
        }

        // Build reproducible CLI snippet if violations exist
        std::string reproCmd;
        if (!violations.empty()) {
            ++invariantFailureCount;
            std::ostringstream cmd;
            cmd << "generate_tool --pack " << args.pack_path;
            for (const auto& tspec : req.targets) {
                if (tspec.mode == GeneratorTargetMode::CoProduct) {
                    cmd << " --target " << tspec.resource_id << "=auto";
                } else {
                    cmd << " --target " << tspec.resource_id << "="
                        << formatDouble(tspec.canonical_rate_per_s, 4) << "/s";
                }
            }
            cmd << " --objective " << objStr
                << " --byproduct " << bypStr;
            if (strictMode) {
                cmd << " --strict";
            }
            if (avoidDupLoops) {
                cmd << " --no-dup-loops";
            }
            for (const auto& ispec : req.inputs) {
                cmd << " --input " << ispec.resource_id;
                if (!ispec.unlimited) {
                    cmd << "=" << formatDouble(ispec.canonical_limit_per_s, 4) << "/s";
                }
                if (ispec.priority != GeneratorInputPriority::Normal) {
                    cmd << ":" << priorityToCliSuffix(ispec.priority);
                }
            }
            for (const auto& g : args.globals) cmd << " --global " << g;
            reproCmd = cmd.str();
        }

        caseRecords.push_back({
            {"case_index", ci},
            {"target", targetRes.id},
            {"rate_per_s", (regime == "coprod_regime_b") ? 0.0 : ratePerS},
            {"regime", regime},
            {"mode", strictMode ? "strict" : "auto_raw"},
            {"avoid_duplication_loops", avoidDupLoops},
            {"has_priority_shift", hasPriorityShift},
            {"objective", objStr},
            {"byproduct", bypStr},
            {"status", generatorStatusToString(genRes.status)},
            {"active_recipes", genRes.active_recipes.size()},
            {"total_built_machines", genRes.total_built_machines},
            {"wysiwyg_max_rel_error", genRes.wysiwyg_max_rel_error},
            {"prune_time_ms", genRes.stats.prune_time_ms},
            {"eval_time_ms", genRes.stats.eval_time_ms},
            {"lp_time_ms", genRes.stats.lp_time_ms},
            {"milp_time_ms", genRes.stats.milp_time_ms},
            {"synthesize_time_ms", genRes.stats.synthesize_time_ms},
            {"layout_time_ms", genRes.stats.layout_time_ms},
            {"total_time_ms", genRes.stats.total_time_ms},
            {"violations", violations},
            {"repro_cmd", reproCmd}
        });

        if (!args.json_output && !violations.empty()) {
            out << "[INVARIANT FAIL #" << ci << "] " << targetRes.id << " ("
                << regime << ", " << (strictMode ? "strict" : "auto_raw")
                << ", " << objStr << ", " << bypStr
                << (avoidDupLoops ? ", no_dup_loops" : "")
                << (hasPriorityShift ? ", prio_shift" : "") << "): ";
            for (size_t vi = 0; vi < violations.size(); ++vi) {
                if (vi > 0) out << "; ";
                out << violations[vi];
            }
            out << "\n  Repro: " << reproCmd << "\n";
        }
    }

    double medianMs = 0.0;
    if (!solveTimes.empty()) {
        std::sort(solveTimes.begin(), solveTimes.end());
        medianMs = solveTimes[solveTimes.size() / 2];
    }
    const double totalWallMs = absl::ToDoubleMilliseconds(absl::Now() - tFuzzStart);

    json fuzzReport = {
        {"pack", pkg->game.id},
        {"data_version", pkg->game.data_version},
        {"seed", args.fuzz_seed},
        {"cases", nCases},
        {"feasible", feasibleCount},
        {"infeasible", infeasibleCount},
        {"invariant_failures", invariantFailureCount},
        {"median_time_ms", medianMs},
        {"max_time_ms", maxTimeMs},
        {"wall_time_ms", totalWallMs},
        {"results", std::move(caseRecords)}
    };

    if (!args.out_path.empty()) {
        std::string writeErr;
        if (!writeJsonAtomic(pathFromUtf8(args.out_path), fuzzReport, writeErr)) {
            err << "Error: " << writeErr << "\n";
            return 2;
        }
    }

    if (args.json_output) {
        out << fuzzReport.dump(2) << "\n";
    } else {
        out << "Fuzz Summary (" << pkg->game.id << "@" << pkg->game.data_version
            << ", seed=" << args.fuzz_seed << ", N=" << nCases << "): "
            << feasibleCount << " feasible, " << infeasibleCount << " infeasible, "
            << invariantFailureCount << " invariant failures | "
            << "median=" << formatDouble(medianMs, 1) << " ms, max=" << formatDouble(maxTimeMs, 1)
            << " ms, wall=" << formatDouble(totalWallMs / 1000.0, 2) << " s\n";
    }

    return (invariantFailureCount == 0) ? 0 : 1;
}

} // namespace generate_tool::detail
