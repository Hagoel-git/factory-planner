#include "tools/generate_tool/GenerateCli.h"
#include "tools/generate_tool/GenerateCliInternal.h"

#include <absl/log/globals.h>
#include <absl/time/clock.h>
#include <absl/time/time.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <memory>
#include <nlohmann/json.hpp>
#include <optional>
#include <sstream>
#include <string_view>

#include "common/FilesystemUtils.h"
#include "common/NumberFormat.h"
#include "core/data/GameDataLoader.h"
#include "core/data/GameDataV4.h"
#include "core/data/NodeEvaluator.h"
#include "core/expr/UserMathExpr.h"
#include "core/graph/FactoryGraph.h"
#include "core/graph/ProductionGenerator.h"

namespace generate_tool {

using json = nlohmann::json;

#ifndef GENERATE_TOOL_VERSION
#define GENERATE_TOOL_VERSION "0.0.0"
#endif

namespace {

constexpr int kProjectFormatVersion = 2;

std::optional<GeneratorInputPriority> parseInputPriorityToken(std::string_view tok) {
    const std::string lower = detail::toLowerCopy(detail::trimCopy(tok));
    if (lower == "free") return GeneratorInputPriority::Free;
    if (lower == "abundant") return GeneratorInputPriority::Abundant;
    if (lower == "normal") return GeneratorInputPriority::Normal;
    if (lower == "scarce") return GeneratorInputPriority::Scarce;
    if (lower == "precious") return GeneratorInputPriority::Precious;
    return std::nullopt;
}

std::optional<gamedata::RateUnit> parseRateUnitToken(std::string_view tok) {
    const std::string lower = detail::toLowerCopy(detail::trimCopy(tok));
    if (lower == "tick" || lower == "t") return gamedata::RateUnit::PerTick;
    if (lower == "s" || lower == "sec" || lower == "second") return gamedata::RateUnit::PerSecond;
    if (lower == "m" || lower == "min" || lower == "minute") return gamedata::RateUnit::PerMinute;
    if (lower == "h" || lower == "hr" || lower == "hour") return gamedata::RateUnit::PerHour;
    return std::nullopt;
}

bool parseRateSpec(
    const gamedata::GamePackage& pkg,
    const std::string& resId,
    std::string_view rawVal,
    std::string& outExpr,
    gamedata::RateUnit& outUnit,
    double& outCanonicalPerSec,
    std::string& outErr) {
    std::string exprPart = detail::trimCopy(rawVal);
    gamedata::RateUnit unit = pkg.units.default_rate;

    const size_t lastSlash = exprPart.rfind('/');
    if (lastSlash != std::string::npos && lastSlash + 1 < exprPart.size()) {
        const std::string_view suffix = std::string_view(exprPart).substr(lastSlash + 1);
        if (auto parsedUnit = parseRateUnitToken(suffix)) {
            unit = *parsedUnit;
            exprPart = detail::trimCopy(std::string_view(exprPart).substr(0, lastSlash));
        }
    }

    if (exprPart.empty()) {
        outErr = "missing rate value for '" + resId + "'";
        return false;
    }

    expr::UserMathOptions mathOpts;
    if (pkg.isResourceRateInvariant(resId)) {
        mathOpts.si_unit = numfmt::parseSiUnit(pkg.resourceDisplayUnit(resId));
    }
    const auto evalRes = expr::evalUserMathExpr(exprPart, mathOpts);
    if (!evalRes.ok || !std::isfinite(evalRes.value)) {
        outErr = "invalid rate expression '" + exprPart + "' for '" + resId + "': " + evalRes.error;
        return false;
    }

    const double scale = pkg.resourceDisplayScale(resId);
    const double unscaled = (scale > 0.0) ? (evalRes.value / scale) : evalRes.value;
    outCanonicalPerSec = pkg.isResourceRateInvariant(resId)
        ? unscaled
        : pkg.fromDisplayRate(unscaled, unit);
    outExpr = exprPart;
    outUnit = unit;
    return true;
}

bool savePreviewProjectFpp(const std::filesystem::path& path, const FactoryGraph& graph, std::string& outErr) {
    json projectData;
    projectData["format_version"] = kProjectFormatVersion;
    projectData["camera"] = {
        {"scroll", json::array({0.0f, 0.0f})},
        {"zoom", 1.0f}
    };
    projectData["graph_data"] = graph.serialize();
    projectData["timestamp"] = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    return detail::writeJsonAtomic(path, projectData, outErr);
}

json coneTraceToJson(const GeneratorConeTrace& trace) {
    json j;
    j["large_cone_mode"] = trace.large_cone_mode;
    j["widening_tier"] = trace.widening_tier;
    j["stratified_hub_resources"] = trace.stratified_hub_resources;
    j["blocked_eval_pruned_recipes"] = trace.blocked_eval_pruned_recipes;
    j["recycling_enrichment_recipes"] = trace.recycling_enrichment_recipes;
    j["max_target_dist"] = trace.max_target_dist;
    j["unreached_targets_in_fwd_bfs"] = trace.unreached_targets_in_fwd_bfs;
    j["zero_dist_recipe_count"] = trace.zero_dist_recipe_count;
    j["zero_dist_param_only_recipe_count"] = trace.zero_dist_param_only_recipe_count;
    j["lp_row_count"] = trace.lp_row_count;
    j["lp_col_count"] = trace.lp_col_count;
    j["lp_min_row_scale"] = trace.lp_min_row_scale;
    j["lp_max_row_scale"] = trace.lp_max_row_scale;
    j["lp_min_col_scale"] = trace.lp_min_col_scale;
    j["lp_max_col_scale"] = trace.lp_max_col_scale;

    json targetDists = json::array();
    for (const auto& td : trace.target_dists) {
        targetDists.push_back({
            {"resource_id", td.resource_id},
            {"reachable", td.reachable},
            {"dist", td.dist}
        });
    }
    j["target_dists"] = std::move(targetDists);

    auto recipesToJson = [](const std::vector<GeneratorConeTraceRecipe>& list) {
        json arr = json::array();
        for (const auto& r : list) {
            arr.push_back({
                {"recipe_idx", r.recipe_idx},
                {"recipe_id", r.recipe_id},
                {"dist", r.dist},
                {"mandatory_input_count", r.mandatory_input_count},
                {"param_input_group_count", r.param_input_group_count},
                {"static_input_count", r.static_input_count},
                {"is_extractor", r.is_extractor},
                {"is_disposal", r.is_disposal}
            });
        }
        return arr;
    };

    j["zero_dist_recipes_sample"] = recipesToJson(trace.zero_dist_recipes_sample);
    j["final_cone_recipes_sample"] = recipesToJson(trace.final_cone_recipes);
    return j;
}

} // namespace

namespace detail {

std::string toLowerCopy(std::string_view s) {
    std::string out(s);
    for (char& ch : out) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return out;
}

std::string trimCopy(std::string_view s) {
    size_t b = 0;
    while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    size_t e = s.size();
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return std::string(s.substr(b, e - b));
}

bool splitKeyValue(std::string_view spec, std::string& outKey, std::string& outVal) {
    const size_t eq = spec.find('=');
    if (eq == std::string_view::npos || eq == 0) {
        return false;
    }
    outKey = trimCopy(spec.substr(0, eq));
    outVal = trimCopy(spec.substr(eq + 1));
    return !outKey.empty();
}

bool parseCliParamValue(std::string_view rawVal, gamedata::ParamValue& outVal, std::string& outErr) {
    const std::string trimmed = trimCopy(rawVal);
    if (trimmed.empty()) {
        outErr = "empty value";
        return false;
    }
    json parsed = json::parse(trimmed.begin(), trimmed.end(), nullptr, false);
    if (!parsed.is_discarded()) {
        if (auto pv = gamedata::ParamValue::fromJson(parsed)) {
            outVal = std::move(*pv);
            return true;
        }
        outErr = "unsupported JSON value type '" + trimmed + "'";
        return false;
    }
    outVal = gamedata::ParamValue::string(trimmed);
    return true;
}

std::filesystem::path resolvePackManifestPath(const std::string& rawPath) {
    std::filesystem::path p = pathFromUtf8(rawPath);
    std::error_code ec;
    if (std::filesystem::is_directory(p, ec)) {
        return p / "game.json";
    }
    return p;
}

std::string formatDouble(double v, int prec) {
    if (!std::isfinite(v)) return "NaN";
    if (std::abs(v) < 1e-12) v = 0.0;
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(prec) << v;
    std::string s = oss.str();
    if (s.find('.') != std::string::npos) {
        while (!s.empty() && s.back() == '0') s.pop_back();
        if (!s.empty() && s.back() == '.') s.pop_back();
    }
    return s;
}

double toDisplayRate(const gamedata::GamePackage& pkg, std::string_view resId,
                     double canonicalPerSec, gamedata::RateUnit unit) {
    const double base = pkg.isResourceRateInvariant(resId)
        ? canonicalPerSec
        : pkg.toDisplayRate(canonicalPerSec, unit);
    return base * pkg.resourceDisplayScale(resId);
}

std::string rateSuffixFor(const gamedata::GamePackage& pkg, std::string_view resId,
                          gamedata::RateUnit unit) {
    const std::string kindUnit = pkg.resourceDisplayUnit(resId);
    if (pkg.isResourceRateInvariant(resId)) {
        return kindUnit.empty() ? "" : (" " + kindUnit);
    }
    const std::string u = gamedata::rateUnitSuffix(unit);
    return kindUnit.empty() ? u : (" " + kindUnit + u);
}

bool writeJsonAtomic(const std::filesystem::path& path, const json& data, std::string& outErr) {
    try {
        if (path.has_parent_path()) {
            std::error_code ec;
            std::filesystem::create_directories(path.parent_path(), ec);
        }
        std::filesystem::path tmp = path;
        tmp += ".tmp";
        {
            std::ofstream ofs(tmp, std::ios::binary);
            if (!ofs) {
                outErr = "Failed to open temporary file for writing: " + pathToUtf8(tmp);
                return false;
            }
            ofs << data.dump(2) << "\n";
            ofs.flush();
            if (!ofs.good()) {
                outErr = "Failed to write JSON data to temporary file: " + pathToUtf8(tmp);
                ofs.close();
                std::error_code ec;
                std::filesystem::remove(tmp, ec);
                return false;
            }
        }
        std::error_code ec;
        std::filesystem::rename(tmp, path, ec);
        if (ec) {
            std::error_code rmEc;
            std::filesystem::remove(path, rmEc);
            ec.clear();
            std::filesystem::rename(tmp, path, ec);
            if (ec) {
                std::filesystem::remove(tmp, rmEc);
                outErr = "Failed to finalize file '" + pathToUtf8(path) + "': " + ec.message();
                return false;
            }
        }
        return true;
    } catch (const std::exception& e) {
        outErr = std::string("Exception while writing JSON file: ") + e.what();
        return false;
    }
}

bool loadPackWithTiming(
    const std::filesystem::path& manifestPath,
    std::shared_ptr<gamedata::GamePackage>& outPkg,
    double& outLoadMs,
    std::ostream& err) {
    auto pkg = std::make_shared<gamedata::GamePackage>();
    gamedata::LoadReport loadReport;
    const absl::Time tLoadStart = absl::Now();
    const bool loaded = gamedata::loadGamePackage(manifestPath, *pkg, loadReport);
    outLoadMs = absl::ToDoubleMilliseconds(absl::Now() - tLoadStart);
    if (!loaded) {
        err << "Error: failed to load pack '" << pathToUtf8(manifestPath) << "'\n";
        for (size_t i = 0; i < std::min<size_t>(loadReport.errors.size(), 5); ++i) {
            err << "  " << loadReport.errors[i].formatted << "\n";
        }
        return false;
    }
    outPkg = std::move(pkg);
    return true;
}

bool resolveGlobalsFromSpecs(
    const gamedata::GamePackage& pkg,
    const std::vector<std::string>& globalSpecs,
    std::unordered_map<std::string, gamedata::ParamValue>& outStoredGlobals,
    gamedata::ResolvedGlobals& outResolvedGlobals,
    std::ostream& err) {
    outStoredGlobals.clear();
    for (const std::string& spec : globalSpecs) {
        std::string key, valStr;
        if (!splitKeyValue(spec, key, valStr)) {
            err << "Error: invalid --global '" << spec << "' (expected <id>=<val>)\n";
            return false;
        }
        if (pkg.findGlobal(key) == nullptr) {
            err << "Error: unknown global '" << key << "' in pack '" << pkg.game.id << "'\n";
            return false;
        }
        gamedata::ParamValue pv;
        std::string parseErr;
        if (!parseCliParamValue(valStr, pv, parseErr)) {
            err << "Error: invalid value for --global '" << key << "': " << parseErr << "\n";
            return false;
        }
        outStoredGlobals[key] = std::move(pv);
    }
    outResolvedGlobals = gamedata::resolveProjectGlobals(pkg, outStoredGlobals);
    return true;
}

bool buildGeneratorRequestFromArgs(
    const gamedata::GamePackage& pkg,
    const Args& args,
    const gamedata::ResolvedGlobals& resolvedGlobals,
    GeneratorRequest& req,
    std::ostream& err) {
    (void)resolvedGlobals;
    req = GeneratorRequest{};
    req.auto_raw_inputs = !args.strict;
    req.include_extractor_nodes = args.include_extractors;
    req.allow_disposal_sinks = !args.no_sinks;
    req.capture_cone_trace = args.trace_cone;
    req.display_rate_unit = pkg.units.default_rate;
    req.enable_milp = !args.no_milp;
    req.auto_expand_tier_enums = !args.no_auto_enum;
    req.avoid_duplication_loops = args.no_dup_loops;
    if (args.simplicity_tol_pct.has_value()) {
        req.simplicity_tolerance = *args.simplicity_tol_pct / 100.0;
    }
    if (args.milp_node_weight.has_value()) {
        req.milp_node_weight = *args.milp_node_weight;
    }
    if (args.milp_timeout_ms.has_value()) {
        req.milp_time_limit_ms = *args.milp_timeout_ms;
    }
    if (args.milp_gap_pct.has_value()) {
        req.milp_relative_gap = *args.milp_gap_pct / 100.0;
    }

    // Objective
    {
        const std::string objLower = toLowerCopy(args.objective);
        if (objLower == "balanced") {
            req.objective = GeneratorObjectiveKind::Balanced;
        } else if (objLower == "raw" || objLower == "raw_inputs") {
            req.objective = GeneratorObjectiveKind::MinimizeRawInputs;
        } else if (objLower == "machines") {
            req.objective = GeneratorObjectiveKind::MinimizeMachines;
        } else if (objLower == "nodes") {
            req.objective = GeneratorObjectiveKind::MinimizeNodes;
        } else if (objLower == "byproducts") {
            req.objective = GeneratorObjectiveKind::MinimizeByproducts;
        } else if (objLower.rfind("metric:", 0) == 0) {
            req.objective = GeneratorObjectiveKind::MinimizeMetric;
            req.objective_metric_id = args.objective.substr(7);
            if (req.objective_metric_id.empty()) {
                err << "Error: --objective metric:<id> requires a non-empty metric ID\n";
                return false;
            }
        } else {
            err << "Error: unknown --objective '" << args.objective
                << "' (expected balanced, raw, machines, nodes, byproducts, or metric:<id>)\n";
            return false;
        }
    }

    // Byproduct policy
    {
        const std::string bypLower = toLowerCopy(args.byproduct);
        if (bypLower == "allow") {
            req.byproduct_policy = GeneratorByproductPolicy::AllowWithPenalty;
        } else if (bypLower == "strict") {
            req.byproduct_policy = GeneratorByproductPolicy::MinimizeStrict;
        } else if (bypLower == "forbid") {
            req.byproduct_policy = GeneratorByproductPolicy::ForbidExcess;
        } else {
            err << "Error: unknown --byproduct '" << args.byproduct
                << "' (expected allow, strict, or forbid)\n";
            return false;
        }
    }

    // Targets: supports <res>=<rate>[/<unit>], <res>=auto, <res>=coproduct, and <res>:auto
    for (const std::string& spec : args.targets) {
        std::string resId, rateStr;
        bool isCoProd = false;
        if (!splitKeyValue(spec, resId, rateStr)) {
            const size_t colon = spec.rfind(':');
            if (colon != std::string::npos && colon > 0 && colon + 1 < spec.size()) {
                const std::string candRes = trimCopy(std::string_view(spec).substr(0, colon));
                const std::string candMode = toLowerCopy(trimCopy(std::string_view(spec).substr(colon + 1)));
                if (candMode == "auto" || candMode == "coproduct" || candMode == "co-product") {
                    resId = candRes;
                    isCoProd = true;
                }
            }
            if (!isCoProd) {
                err << "Error: invalid --target '" << spec << "' (expected <res>=<rate>[/<unit>] or <res>=auto)\n";
                return false;
            }
        } else {
            const std::string modeLower = toLowerCopy(rateStr);
            if (modeLower == "auto" || modeLower == "coproduct" || modeLower == "co-product") {
                isCoProd = true;
            }
        }
        const std::string resolvedId = pkg.resolveResourceId(resId);
        if (pkg.findResource(resolvedId) == nullptr) {
            err << "Error: unknown target resource '" << resId << "' in pack '" << pkg.game.id << "'\n";
            return false;
        }
        GeneratorTargetSpec tspec;
        tspec.resource_id = resolvedId;
        if (isCoProd) {
            tspec.mode = GeneratorTargetMode::CoProduct;
            tspec.canonical_rate_per_s = 0.0;
        } else {
            std::string parseErr;
            if (!parseRateSpec(pkg, resolvedId, rateStr,
                               tspec.rate_expr, tspec.rate_unit, tspec.canonical_rate_per_s, parseErr)) {
                err << "Error: invalid --target '" << spec << "': " << parseErr << "\n";
                return false;
            }
        }
        req.targets.push_back(std::move(tspec));
    }

    // Inputs: supports <res>[:<priority>][=<limit>[/<unit>]] and <res>=<limit>[/<unit>]:<priority>
    for (const std::string& spec : args.inputs) {
        const size_t eq = spec.find('=');
        std::string rawResPart = (eq == std::string::npos) ? trimCopy(spec) : trimCopy(spec.substr(0, eq));
        std::string rawLimitPart = (eq == std::string::npos) ? std::string{} : trimCopy(spec.substr(eq + 1));
        if (rawResPart.empty()) {
            err << "Error: invalid --input '" << spec << "'\n";
            return false;
        }

        GeneratorInputPriority priority = GeneratorInputPriority::Normal;
        bool hasPriority = false;
        std::string resId = rawResPart;

        // Only strip :<suffix> from resPart if rawResPart is NOT itself a literal resource ID.
        if (pkg.findResource(pkg.resolveResourceId(rawResPart)) == nullptr) {
            const size_t colon = rawResPart.rfind(':');
            if (colon != std::string::npos && colon > 0 && colon + 1 < rawResPart.size()) {
                const std::string candRes = trimCopy(rawResPart.substr(0, colon));
                const std::string candPrio = trimCopy(rawResPart.substr(colon + 1));
                if (auto parsedPrio = parseInputPriorityToken(candPrio)) {
                    resId = candRes;
                    priority = *parsedPrio;
                    hasPriority = true;
                } else if (pkg.findResource(pkg.resolveResourceId(candRes)) != nullptr) {
                    err << "Error: invalid priority '" << candPrio << "' in --input '" << spec
                        << "' (expected free, abundant, normal, scarce, or precious)\n";
                    return false;
                }
            }
        }

        const std::string resolvedId = pkg.resolveResourceId(resId);
        if (pkg.findResource(resolvedId) == nullptr) {
            err << "Error: unknown input resource '" << resId << "' in pack '" << pkg.game.id << "'\n";
            return false;
        }

        GeneratorInputSpec ispec;
        ispec.resource_id = resolvedId;
        ispec.priority = priority;
        if (eq == std::string::npos) {
            ispec.enabled = true;
            ispec.unlimited = true;
        } else {
            std::string limitStr = rawLimitPart;
            if (!hasPriority) {
                const size_t colon = limitStr.rfind(':');
                if (colon != std::string::npos && colon > 0 && colon + 1 < limitStr.size()) {
                    const std::string candPrio = trimCopy(limitStr.substr(colon + 1));
                    if (auto parsedPrio = parseInputPriorityToken(candPrio)) {
                        priority = *parsedPrio;
                        ispec.priority = priority;
                        limitStr = trimCopy(limitStr.substr(0, colon));
                    } else {
                        err << "Error: invalid priority '" << candPrio << "' in --input '" << spec
                            << "' (expected free, abundant, normal, scarce, or precious)\n";
                        return false;
                    }
                }
            }
            const std::string lowerLimit = toLowerCopy(limitStr);
            if (lowerLimit == "inf" || lowerLimit == "unlimited") {
                ispec.enabled = true;
                ispec.unlimited = true;
            } else {
                std::string parseErr;
                if (!parseRateSpec(pkg, resolvedId, limitStr,
                                   ispec.limit_expr, ispec.limit_unit, ispec.canonical_limit_per_s, parseErr)) {
                    err << "Error: invalid --input '" << spec << "': " << parseErr << "\n";
                    return false;
                }
                if (ispec.canonical_limit_per_s <= 0.0) {
                    ispec.enabled = false;
                    ispec.unlimited = false;
                    ispec.canonical_limit_per_s = 0.0;
                } else {
                    ispec.enabled = true;
                    ispec.unlimited = false;
                }
            }
        }
        req.inputs.push_back(std::move(ispec));
    }

    // Recipe picker filters
    for (const std::string& spec : args.filters) {
        std::string filterId, valStr;
        if (!splitKeyValue(spec, filterId, valStr)) {
            err << "Error: invalid --filter '" << spec << "' (expected <id>=<val>)\n";
            return false;
        }
        const gamedata::RecipePickerFilterDef* fdef = nullptr;
        for (const auto& f : pkg.recipe_picker.filters) {
            if (f.id == filterId) {
                fdef = &f;
                break;
            }
        }
        if (fdef == nullptr) {
            err << "Error: unknown recipe_picker filter '" << filterId << "' in pack '" << pkg.game.id << "'\n";
            return false;
        }
        switch (fdef->type) {
            case gamedata::RecipePickerFilterType::Enum:
                req.picker_filters.enum_filters[filterId] = valStr;
                break;
            case gamedata::RecipePickerFilterType::Tristate: {
                const std::string low = toLowerCopy(valStr);
                if (low == "any") {
                    req.picker_filters.tristate_filters[filterId] = gamedata::RecipePickerTristate::Any;
                } else if (low == "yes" || low == "only" || low == "true" || low == "1") {
                    req.picker_filters.tristate_filters[filterId] = gamedata::RecipePickerTristate::Yes;
                } else if (low == "no" || low == "exclude" || low == "false" || low == "0") {
                    req.picker_filters.tristate_filters[filterId] = gamedata::RecipePickerTristate::No;
                } else {
                    err << "Error: invalid tristate value '" << valStr << "' for --filter '" << filterId
                        << "' (expected any, yes/only/true, or no/exclude/false)\n";
                    return false;
                }
                break;
            }
            case gamedata::RecipePickerFilterType::Range: {
                gamedata::RecipePickerRangeValue rv;
                auto parseNum = [&](std::string_view s, double& outNum) -> bool {
                    const std::string t = trimCopy(s);
                    if (t.empty()) return false;
                    const auto er = expr::evalUserMathExpr(t);
                    if (!er.ok || !std::isfinite(er.value)) return false;
                    outNum = er.value;
                    return true;
                };
                const size_t dots = valStr.find("..");
                if (dots != std::string::npos) {
                    const std::string left = trimCopy(std::string_view(valStr).substr(0, dots));
                    const std::string right = trimCopy(std::string_view(valStr).substr(dots + 2));
                    double v = 0.0;
                    if (!left.empty()) {
                        if (!parseNum(left, v)) {
                            err << "Error: invalid range min '" << left << "' for --filter '" << filterId << "'\n";
                            return false;
                        }
                        rv.min_val = v;
                    }
                    if (!right.empty()) {
                        if (!parseNum(right, v)) {
                            err << "Error: invalid range max '" << right << "' for --filter '" << filterId << "'\n";
                            return false;
                        }
                        rv.max_val = v;
                    }
                } else if (valStr.rfind("<=", 0) == 0) {
                    double v = 0.0;
                    if (!parseNum(std::string_view(valStr).substr(2), v)) {
                        err << "Error: invalid range '" << valStr << "' for --filter '" << filterId << "'\n";
                        return false;
                    }
                    rv.max_val = v;
                } else if (valStr.rfind(">=", 0) == 0) {
                    double v = 0.0;
                    if (!parseNum(std::string_view(valStr).substr(2), v)) {
                        err << "Error: invalid range '" << valStr << "' for --filter '" << filterId << "'\n";
                        return false;
                    }
                    rv.min_val = v;
                } else {
                    double v = 0.0;
                    if (!parseNum(valStr, v)) {
                        err << "Error: invalid numeric range '" << valStr << "' for --filter '" << filterId << "'\n";
                        return false;
                    }
                    rv.min_val = v;
                    rv.max_val = v;
                }
                req.picker_filters.range_filters[filterId] = rv;
                break;
            }
        }
    }

    // Default node parameter overrides (with enum 'auto' / 'default' mode shorthands)
    for (const std::string& spec : args.params) {
        std::string paramId, valStr;
        if (!splitKeyValue(spec, paramId, valStr)) {
            err << "Error: invalid --param '" << spec << "' (expected <id>=<val>)\n";
            return false;
        }
        if (const gamedata::ParameterDef* pdef = pkg.findParameter(paramId);
            pdef != nullptr && pdef->type == gamedata::ParameterType::Enum) {
            const gamedata::OptionSet* oset = pkg.findOptionSet(pdef->option_set);
            const std::string lowVal = toLowerCopy(valStr);
            const bool literalOpt = (oset != nullptr && oset->findOption(valStr) != nullptr);
            if (!literalOpt && lowVal == "auto") {
                req.auto_enum_params.insert(paramId);
                req.default_param_overrides.erase(paramId);
                req.fixed_default_enum_params.erase(paramId);
                continue;
            }
            if (!literalOpt && (lowVal == "default" || lowVal == "pack_default")) {
                req.fixed_default_enum_params.insert(paramId);
                req.default_param_overrides.erase(paramId);
                req.auto_enum_params.erase(paramId);
                continue;
            }
        }
        gamedata::ParamValue pv;
        std::string parseErr;
        if (!parseCliParamValue(valStr, pv, parseErr)) {
            err << "Error: invalid value for --param '" << paramId << "': " << parseErr << "\n";
            return false;
        }
        req.default_param_overrides[paramId] = std::move(pv);
        req.auto_enum_params.erase(paramId);
        req.fixed_default_enum_params.erase(paramId);
    }

    // Blacklists
    for (const std::string& rid : args.blacklist_recipes) {
        addBlacklistEntry(req, GeneratorBlacklistKind::Recipe, pkg.resolveRecipeId(rid));
    }
    for (const std::string& mid : args.blacklist_machines) {
        addBlacklistEntry(req, GeneratorBlacklistKind::Machine, pkg.resolveMachineId(mid));
    }
    for (const std::string& iid : args.blacklist_inputs) {
        addBlacklistEntry(req, GeneratorBlacklistKind::ResourceInput, pkg.resolveResourceId(iid));
    }
    for (const std::string& fid : args.forbid_excess_resources) {
        const std::string resolvedId = pkg.resolveResourceId(fid);
        if (pkg.findResource(resolvedId) == nullptr) {
            err << "Error: unknown --forbid-excess resource '" << fid << "' in pack '" << pkg.game.id << "'\n";
            return false;
        }
        req.forbid_excess_resources.insert(resolvedId);
    }

    return true;
}

size_t countTinyActiveNodes(const GeneratorResult& genRes, double threshold) {
    size_t count = 0;
    for (const auto& ar : genRes.active_recipes) {
        if (ar.machine_count > 0.0 && ar.machine_count < threshold) {
            ++count;
        }
    }
    return count;
}

json metricsToJson(
    const gamedata::GamePackage& pkg,
    const std::vector<gamedata::MetricTotal>& metrics) {
    json arr = json::array();
    for (const auto& mt : metrics) {
        if (!mt.has_value) continue;
        const gamedata::MetricDef* mdef = pkg.findMetric(mt.metric_id);
        json obj = {
            {"id", mt.metric_id},
            {"label", (mdef && !mdef->label.empty()) ? mdef->label : mt.metric_id},
            {"unit", mdef ? mdef->unit : std::string{}},
            {"value", mt.split_sign ? mt.net_sum : mt.value},
            {"split_sign", mt.split_sign},
            {"contributing_nodes", mt.contributing_nodes}
        };
        if (mt.split_sign) {
            obj["positive_sum"] = mt.positive_sum;
            obj["negative_sum"] = mt.negative_sum;
            obj["net_sum"] = mt.net_sum;
        }
        arr.push_back(std::move(obj));
    }
    return arr;
}

std::optional<double> findMetricValue(
    const std::vector<gamedata::MetricTotal>& metrics,
    std::string_view metricId,
    const gamedata::GamePackage* pkg,
    std::string* outUnit) {
    for (const auto& mt : metrics) {
        if (!mt.has_value || mt.metric_id != metricId) continue;
        if (outUnit != nullptr && pkg != nullptr) {
            if (const auto* mdef = pkg->findMetric(mt.metric_id)) {
                *outUnit = mdef->unit;
            }
        }
        return mt.split_sign ? mt.positive_sum : mt.value;
    }
    return std::nullopt;
}

} // namespace detail

void printHelp(std::ostream& out) {
    out << "generate_tool " << GENERATE_TOOL_VERSION
        << " — headless Production Generator CLI for Factory Planner\n\n"
        << "Usage:\n"
        << "  generate_tool --pack <path/to/game.json> --target <res>=<rate>[/<unit>] [options]\n"
        << "  generate_tool --inspect-project <file.fpp> --pack <path/to/game.json> [--json]\n"
        << "  generate_tool --eval <suite.json> [--packs-dir <dir>] [--baseline <prev.json>] [--out <report.json>]\n"
        << "  generate_tool --fuzz <N> --pack <path/to/game.json> [--seed <S>] [--global <id>=<val>] [--out <report.json>]\n\n"
        << "Single-Run Options:\n"
        << "  --pack <path>                   Path to pack game.json (or directory containing it)\n"
        << "  --target <res>=<rate>[/<unit>]|auto  Desired output target (repeatable; 'auto' = co-product)\n"
        << "  --input <res>[:<prio>][=<lim>[/<unit>]]  Input resource (prio: free|abundant|normal|scarce|precious)\n"
        << "  --strict                          Strict listed-only input mode (disable auto raw inputs)\n"
        << "  --objective <mode>                balanced (default) | raw | machines | nodes | byproducts | metric:<id>\n"
        << "  --byproduct <policy>              allow (default) | strict | forbid\n"
        << "  --simplicity-tol <pct>            Simplicity tolerance % for continuous objectives (0..50)\n"
        << "  --milp-node-weight <lambda>       Override Stage 3 MILP node weight lambda\n"
        << "  --milp-timeout-ms <ms>            MILP solver wall-clock time limit in ms (default 1500)\n"
        << "  --milp-gap <pct>                  MILP relative optimality gap % (default 0.2)\n"
        << "  --no-milp                         Disable discrete MILP (pure continuous LP baseline)\n"
        << "  --no-auto-enum                    Disable automatic Pareto tier-aware enum expansion\n"
        << "  --no-dup-loops                    In Auto-Raw mode, ban net-positive matter duplication loops via Farkas check\n"
        << "  --global <id>=<val>               Override project global value (repeatable)\n"
        << "  --filter <id>=<val>               Set recipe_picker filter (repeatable; range: min..max, <=max, >=min)\n"
        << "  --param <id>=<val>                Set node param override (for enums: 'auto' = Pareto, 'default' = pack default)\n"
        << "  --blacklist-recipe <id>           Blacklist a recipe ID (repeatable)\n"
        << "  --blacklist-machine <id>          Blacklist a machine ID (repeatable)\n"
        << "  --blacklist-input <id>            Disable an input resource ID (repeatable)\n"
        << "  --forbid-excess <res_id>          Forbid excess output on a specific byproduct resource (repeatable)\n"
        << "  --include-extractors              Include in=[] extractor machines instead of source terminals\n"
        << "  --no-sinks                        Disallow disposal sink recipes for excess byproducts\n"
        << "  --trace-cone                      Capture and report Stage B cone / Stage D scaling trace\n"
        << "  --save <out.fpp>                  Save generated preview graph as a .fpp v2 project file\n\n"
        << "Inspection, Evaluation & Fuzz Modes:\n"
        << "  --inspect-project <file.fpp>      Solve a .fpp project and report ground-truth inputs, machines & metrics\n"
        << "  --eval <suite.json>               Run a multi-scenario curated eval suite (6-axis scorecard)\n"
        << "  --packs-dir <dir>                 Base directory for resolving pack paths in --eval\n"
        << "  --baseline <prev.json>            Compare --eval results against a saved baseline report\n"
        << "  --only <substr>                   Run only scenarios whose ID contains <substr> in --eval\n"
        << "  --fuzz <N>                        Run N deterministic constrained-random invariant tests on --pack\n"
        << "  --seed <S>                        PRNG seed for --fuzz (default 42)\n"
        << "  --out <report.json>               Write JSON report for --eval or --fuzz\n\n"
        << "General:\n"
        << "  --json                            Emit machine-readable JSON to stdout\n"
        << "  -v, --verbose                     Emit INFO logs (including ProductionGenerator summary) to stderr\n"
        << "  -h, --help                        Show this help text\n"
        << "  --version                         Show tool version\n";
}

ParseResult parseArgs(const std::vector<std::string>& argv) {
    ParseResult res;

    auto requireValue = [&](size_t& i, std::string_view flagName,
                            std::optional<std::string> inlineVal,
                            std::string& outVal) -> bool {
        if (inlineVal.has_value()) {
            outVal = *inlineVal;
            return true;
        }
        if (i + 1 >= argv.size()) {
            res.ok = false;
            res.exit_code = 2;
            res.error = "missing value for option '" + std::string(flagName) + "'";
            return false;
        }
        outVal = argv[++i];
        return true;
    };

    for (size_t i = 0; i < argv.size(); ++i) {
        const std::string& raw = argv[i];
        if (raw == "-h" || raw == "--help") {
            res.args.show_help = true;
            return res;
        }
        if (raw == "--version") {
            res.args.show_version = true;
            return res;
        }
        if (raw == "--strict") {
            res.args.strict = true;
            continue;
        }
        if (raw == "--include-extractors") {
            res.args.include_extractors = true;
            continue;
        }
        if (raw == "--no-sinks") {
            res.args.no_sinks = true;
            continue;
        }
        if (raw == "--no-milp") {
            res.args.no_milp = true;
            continue;
        }
        if (raw == "--no-auto-enum") {
            res.args.no_auto_enum = true;
            continue;
        }
        if (raw == "--no-dup-loops") {
            res.args.no_dup_loops = true;
            continue;
        }
        if (raw == "--trace-cone") {
            res.args.trace_cone = true;
            continue;
        }
        if (raw == "--json") {
            res.args.json_output = true;
            continue;
        }
        if (raw == "-v" || raw == "--verbose") {
            res.args.verbose = true;
            continue;
        }

        std::string flagName = raw;
        std::optional<std::string> inlineVal;
        if (raw.rfind("--", 0) == 0) {
            const size_t eq = raw.find('=');
            if (eq != std::string::npos) {
                flagName = raw.substr(0, eq);
                inlineVal = raw.substr(eq + 1);
            }
        }

        std::string val;
        if (flagName == "--pack") {
            if (!requireValue(i, flagName, inlineVal, val)) return res;
            res.args.pack_path = std::move(val);
        } else if (flagName == "--target") {
            if (!requireValue(i, flagName, inlineVal, val)) return res;
            res.args.targets.push_back(std::move(val));
        } else if (flagName == "--input") {
            if (!requireValue(i, flagName, inlineVal, val)) return res;
            res.args.inputs.push_back(std::move(val));
        } else if (flagName == "--objective") {
            if (!requireValue(i, flagName, inlineVal, val)) return res;
            res.args.objective = std::move(val);
        } else if (flagName == "--byproduct") {
            if (!requireValue(i, flagName, inlineVal, val)) return res;
            res.args.byproduct = std::move(val);
        } else if (flagName == "--simplicity-tol") {
            if (!requireValue(i, flagName, inlineVal, val)) return res;
            try {
                size_t pos = 0;
                const double pct = std::stod(val, &pos);
                if (pos != val.size() || !std::isfinite(pct) || pct < 0.0 || pct > 50.0) {
                    throw std::invalid_argument("range");
                }
                res.args.simplicity_tol_pct = pct;
            } catch (...) {
                res.ok = false;
                res.exit_code = 2;
                res.error = "invalid --simplicity-tol '" + val + "' (expected percentage 0..50)";
                return res;
            }
        } else if (flagName == "--milp-node-weight") {
            if (!requireValue(i, flagName, inlineVal, val)) return res;
            try {
                size_t pos = 0;
                const double lam = std::stod(val, &pos);
                if (pos != val.size() || !std::isfinite(lam) || lam < 0.0 || lam > 1000.0) {
                    throw std::invalid_argument("range");
                }
                res.args.milp_node_weight = lam;
            } catch (...) {
                res.ok = false;
                res.exit_code = 2;
                res.error = "invalid --milp-node-weight '" + val + "' (expected number 0..1000)";
                return res;
            }
        } else if (flagName == "--milp-timeout-ms") {
            if (!requireValue(i, flagName, inlineVal, val)) return res;
            try {
                size_t pos = 0;
                const int ms = std::stoi(val, &pos);
                if (pos != val.size() || ms < 50 || ms > 60000) {
                    throw std::invalid_argument("range");
                }
                res.args.milp_timeout_ms = ms;
            } catch (...) {
                res.ok = false;
                res.exit_code = 2;
                res.error = "invalid --milp-timeout-ms '" + val + "' (expected integer 50..60000)";
                return res;
            }
        } else if (flagName == "--milp-gap") {
            if (!requireValue(i, flagName, inlineVal, val)) return res;
            try {
                size_t pos = 0;
                const double pct = std::stod(val, &pos);
                if (pos != val.size() || !std::isfinite(pct) || pct < 0.0 || pct > 50.0) {
                    throw std::invalid_argument("range");
                }
                res.args.milp_gap_pct = pct;
            } catch (...) {
                res.ok = false;
                res.exit_code = 2;
                res.error = "invalid --milp-gap '" + val + "' (expected percentage 0..50)";
                return res;
            }
        } else if (flagName == "--global") {
            if (!requireValue(i, flagName, inlineVal, val)) return res;
            res.args.globals.push_back(std::move(val));
        } else if (flagName == "--filter") {
            if (!requireValue(i, flagName, inlineVal, val)) return res;
            res.args.filters.push_back(std::move(val));
        } else if (flagName == "--param") {
            if (!requireValue(i, flagName, inlineVal, val)) return res;
            res.args.params.push_back(std::move(val));
        } else if (flagName == "--blacklist-recipe") {
            if (!requireValue(i, flagName, inlineVal, val)) return res;
            res.args.blacklist_recipes.push_back(std::move(val));
        } else if (flagName == "--blacklist-machine") {
            if (!requireValue(i, flagName, inlineVal, val)) return res;
            res.args.blacklist_machines.push_back(std::move(val));
        } else if (flagName == "--blacklist-input") {
            if (!requireValue(i, flagName, inlineVal, val)) return res;
            res.args.blacklist_inputs.push_back(std::move(val));
        } else if (flagName == "--forbid-excess") {
            if (!requireValue(i, flagName, inlineVal, val)) return res;
            res.args.forbid_excess_resources.push_back(std::move(val));
        } else if (flagName == "--save") {
            if (!requireValue(i, flagName, inlineVal, val)) return res;
            res.args.save_path = std::move(val);
        } else if (flagName == "--inspect-project") {
            if (!requireValue(i, flagName, inlineVal, val)) return res;
            res.args.inspect_project_path = std::move(val);
        } else if (flagName == "--eval") {
            if (!requireValue(i, flagName, inlineVal, val)) return res;
            res.args.eval_suite_path = std::move(val);
        } else if (flagName == "--packs-dir") {
            if (!requireValue(i, flagName, inlineVal, val)) return res;
            res.args.packs_dir = std::move(val);
        } else if (flagName == "--baseline") {
            if (!requireValue(i, flagName, inlineVal, val)) return res;
            res.args.baseline_path = std::move(val);
        } else if (flagName == "--out") {
            if (!requireValue(i, flagName, inlineVal, val)) return res;
            res.args.out_path = std::move(val);
        } else if (flagName == "--only") {
            if (!requireValue(i, flagName, inlineVal, val)) return res;
            res.args.eval_only = std::move(val);
        } else if (flagName == "--fuzz") {
            if (!requireValue(i, flagName, inlineVal, val)) return res;
            try {
                size_t pos = 0;
                const int n = std::stoi(val, &pos);
                if (pos != val.size() || n < 1 || n > 10000) {
                    throw std::invalid_argument("range");
                }
                res.args.fuzz_count = n;
            } catch (...) {
                res.ok = false;
                res.exit_code = 2;
                res.error = "invalid --fuzz '" + val + "' (expected integer 1..10000)";
                return res;
            }
        } else if (flagName == "--seed") {
            if (!requireValue(i, flagName, inlineVal, val)) return res;
            try {
                size_t pos = 0;
                const uint64_t seed = std::stoull(val, &pos);
                if (pos != val.size()) {
                    throw std::invalid_argument("range");
                }
                res.args.fuzz_seed = seed;
            } catch (...) {
                res.ok = false;
                res.exit_code = 2;
                res.error = "invalid --seed '" + val + "' (expected unsigned integer)";
                return res;
            }
        } else {
            res.ok = false;
            res.exit_code = 2;
            res.error = "unknown option '" + raw + "'";
            return res;
        }
    }

    const int specialModes =
        (!res.args.inspect_project_path.empty() ? 1 : 0) +
        (!res.args.eval_suite_path.empty() ? 1 : 0) +
        (res.args.fuzz_count.has_value() ? 1 : 0);
    if (specialModes > 1) {
        res.ok = false;
        res.exit_code = 2;
        res.error = "options --inspect-project, --eval, and --fuzz are mutually exclusive";
        return res;
    }

    if (!res.args.eval_suite_path.empty()) {
        return res;
    }

    if (res.args.pack_path.empty()) {
        res.ok = false;
        res.exit_code = 2;
        res.error = "missing required option '--pack <path/to/game.json>'";
        return res;
    }

    if (!res.args.inspect_project_path.empty() || res.args.fuzz_count.has_value()) {
        return res;
    }

    if (res.args.targets.empty()) {
        res.ok = false;
        res.exit_code = 2;
        res.error = "at least one '--target <res>=<rate>[/<unit>]' is required";
        return res;
    }

    return res;
}

int runGenerateCli(const std::vector<std::string>& argv, std::ostream& out, std::ostream& err) {
    if (argv.empty()) {
        printHelp(out);
        return 0;
    }

    const ParseResult parsed = parseArgs(argv);
    if (!parsed.ok) {
        err << "Error: " << parsed.error << "\n";
        err << "Run with --help for usage.\n";
        return parsed.exit_code;
    }

    const Args& args = parsed.args;
    if (args.show_help) {
        printHelp(out);
        return 0;
    }
    if (args.show_version) {
        out << "generate_tool " << GENERATE_TOOL_VERSION << "\n";
        return 0;
    }

    const auto prevStderrThreshold = absl::StderrThreshold();
    int prevVLogLevel = 0;
    if (args.verbose) {
        absl::SetStderrThreshold(absl::LogSeverityAtLeast::kInfo);
        prevVLogLevel = absl::SetGlobalVLogLevel(1);
    }
    struct ThresholdRestore {
        absl::LogSeverityAtLeast prev;
        bool restoreVLog = false;
        int prevVLog = 0;
        ~ThresholdRestore() {
            if (restoreVLog) absl::SetGlobalVLogLevel(prevVLog);
            absl::SetStderrThreshold(prev);
        }
    } thresholdGuard{prevStderrThreshold, args.verbose, prevVLogLevel};

    if (!args.inspect_project_path.empty()) {
        return detail::runInspectProject(args, out, err);
    }
    if (!args.eval_suite_path.empty()) {
        return detail::runEvalSuite(args, out, err);
    }
    if (args.fuzz_count.has_value()) {
        return detail::runFuzzMode(args, out, err);
    }

    // 1. Load GamePackage
    const std::filesystem::path manifestPath = detail::resolvePackManifestPath(args.pack_path);
    std::shared_ptr<gamedata::GamePackage> pkg;
    double loadMs = 0.0;
    if (!detail::loadPackWithTiming(manifestPath, pkg, loadMs, err)) {
        return 2;
    }

    // 2. Resolve Project Globals
    std::unordered_map<std::string, gamedata::ParamValue> storedGlobals;
    gamedata::ResolvedGlobals resolvedGlobals;
    if (!detail::resolveGlobalsFromSpecs(*pkg, args.globals, storedGlobals, resolvedGlobals, err)) {
        return 2;
    }

    // 3. Build GeneratorRequest
    GeneratorRequest req;
    if (!detail::buildGeneratorRequestFromArgs(*pkg, args, resolvedGlobals, req, err)) {
        return 2;
    }

    // 4. Build CatalogIncidenceIndex and run ProductionGenerator::generate
    const CatalogIncidenceIndex index = CatalogIncidenceIndex::build(*pkg, resolvedGlobals, 1);
    const GeneratorResult genRes = ProductionGenerator::generate(
        pkg, req, index, resolvedGlobals, {}, &storedGlobals);

    // 5. Optional --save <out.fpp>
    std::string savedPathStr;
    if (!args.save_path.empty()) {
        if (genRes.status != GeneratorStatus::Success || !genRes.preview_graph) {
            err << "Warning: skipping --save '" << args.save_path
                << "' because generation did not succeed (status="
                << generatorStatusToString(genRes.status) << ")\n";
        } else {
            const std::filesystem::path savePath = pathFromUtf8(args.save_path);
            std::string saveErr;
            if (!savePreviewProjectFpp(savePath, *genRes.preview_graph, saveErr)) {
                err << "Error: " << saveErr << "\n";
                return 2;
            }
            savedPathStr = pathToUtf8(savePath);
        }
    }

    const gamedata::RateUnit dispUnit = pkg->units.default_rate;
    const size_t tinyNodes = detail::countTinyActiveNodes(genRes);

    // 6. Emit output (JSON or human text)
    if (args.json_output) {
        json j;
        j["pack"] = {
            {"id", pkg->game.id},
            {"name", pkg->game.name},
            {"data_version", pkg->game.data_version},
            {"default_rate_unit", gamedata::rateUnitSuffix(dispUnit)},
            {"load_time_ms", loadMs}
        };
        j["status"] = generatorStatusToString(genRes.status);
        j["error_message"] = genRes.error_message;
        j["mode"] = req.auto_raw_inputs ? "auto_raw" : "strict";
        j["objective"] = args.objective;
        j["byproduct_policy"] = args.byproduct;
        j["total_machines"] = genRes.total_machines;
        j["total_built_machines"] = genRes.total_built_machines;
        j["tiny_nodes_lt_1e3"] = tinyNodes;
        j["lp_primary_objective"] = genRes.lp_primary_objective;
        j["lp_stage1_objective"] = genRes.lp_stage1_objective;
        j["primary_overhead_pct"] = genRes.primary_overhead_pct;
        j["simplicity_tolerance"] = req.simplicity_tolerance;
        j["milp_node_weight"] = req.milp_node_weight;
        j["milp_solver"] = genRes.stats.milp_solver_name;
        j["milp_status"] = generatorMilpStatusToString(genRes.stats.milp_status);
        j["wysiwyg_verified"] = genRes.wysiwyg_verified;
        j["wysiwyg_max_rel_error"] = genRes.wysiwyg_max_rel_error;
        if (!savedPathStr.empty()) {
            j["saved_path"] = savedPathStr;
        }

        j["metrics"] = detail::metricsToJson(*pkg, genRes.total_metrics);

        j["stats"] = {
            {"total_pack_recipes", genRes.stats.total_pack_recipes},
            {"backward_cone_recipes", genRes.stats.backward_cone_recipes},
            {"forward_cone_recipes", genRes.stats.forward_cone_recipes},
            {"final_cone_recipes", genRes.stats.final_cone_recipes},
            {"evaluated_candidates", genRes.stats.evaluated_candidates},
            {"enum_expanded_candidates", genRes.stats.enum_expanded_candidates},
            {"milp_surviving_candidates", genRes.stats.milp_surviving_candidates},
            {"active_recipes", genRes.stats.active_recipes},
            {"strict_pruned_recipes", genRes.stats.strict_pruned_recipes},
            {"recycling_enrichment_recipes", genRes.stats.recycling_enrichment_recipes},
            {"large_cone_mode", genRes.stats.large_cone_mode},
            {"wysiwyg_pin_iterations", genRes.stats.wysiwyg_pin_iterations},
            {"wysiwyg_pins_added", genRes.stats.wysiwyg_pins_added},
            {"index_time_ms", genRes.stats.index_time_ms},
            {"prune_time_ms", genRes.stats.prune_time_ms},
            {"eval_time_ms", genRes.stats.eval_time_ms},
            {"lp_time_ms", genRes.stats.lp_time_ms},
            {"milp_time_ms", genRes.stats.milp_time_ms},
            {"synthesize_time_ms", genRes.stats.synthesize_time_ms},
            {"layout_time_ms", genRes.stats.layout_time_ms},
            {"total_time_ms", genRes.stats.total_time_ms}
        };

        auto rateVecToJson = [&](const std::vector<GeneratorResourceRate>& vec, bool includeCoProd) {
            json arr = json::array();
            for (const auto& r : vec) {
                json obj = {
                    {"resource_id", r.resource_id},
                    {"rate_per_s", r.rate_per_s},
                    {"display_rate", detail::toDisplayRate(*pkg, r.resource_id, r.rate_per_s, dispUnit)},
                    {"is_natural_raw", r.is_natural_raw}
                };
                if (includeCoProd) {
                    obj["is_coproduct"] = r.is_coproduct;
                }
                arr.push_back(std::move(obj));
            }
            return arr;
        };

        j["produced_targets"] = rateVecToJson(genRes.produced_targets, true);
        j["used_inputs"] = rateVecToJson(genRes.used_inputs, false);
        j["excess_byproducts"] = rateVecToJson(genRes.excess_byproducts, false);

        json activeArr = json::array();
        for (const auto& ar : genRes.active_recipes) {
            const double built = (ar.machine_count > 1e-9)
                ? std::ceil(std::max(0.0, ar.machine_count - 1e-9))
                : 0.0;
            json recObj = {
                {"recipe_id", ar.recipe_id},
                {"machine_id", ar.machine_id},
                {"crafts_per_s", ar.crafts_per_s},
                {"machine_count", ar.machine_count},
                {"built_machines", built}
            };
            if (genRes.preview_graph) {
                if (const Node* node = genRes.preview_graph->getNode(ar.graph_node_id)) {
                    if (!node->params.empty()) {
                        json paramsJson = json::object();
                        for (const auto& [pk, pv] : node->params) {
                            paramsJson[pk] = pv.toJson();
                        }
                        recObj["params"] = std::move(paramsJson);
                    }
                }
            }
            activeArr.push_back(std::move(recObj));
        }
        j["active_recipes"] = std::move(activeArr);

        if (genRes.status == GeneratorStatus::Infeasible) {
            json diags = json::array();
            for (const auto& d : genRes.infeasibility.diagnostics) {
                json fixes = json::array();
                for (const auto& f : d.fixes) {
                    fixes.push_back({
                        {"target_id", f.target_id},
                        {"label", f.label},
                        {"suggested_value", f.suggested_value}
                    });
                }
                diags.push_back({
                    {"summary", d.summary},
                    {"detail", d.detail},
                    {"fixes", std::move(fixes)}
                });
            }
            j["infeasibility"] = {
                {"tier", genRes.infeasibility.tier},
                {"max_achievable_saturation", genRes.infeasibility.max_achievable_saturation},
                {"diagnostics", std::move(diags)}
            };
        }

        if (genRes.cone_trace.has_value()) {
            j["cone_trace"] = coneTraceToJson(*genRes.cone_trace);
        }

        out << j.dump(2) << "\n";
    } else {
        out << "Pack: " << pkg->game.id << " (" << pkg->game.data_version << ", "
            << pkg->recipes.size() << " recipes, load=" << detail::formatDouble(loadMs, 1) << " ms)\n";
        out << "Status: " << generatorStatusToString(genRes.status)
            << " | mode=" << (req.auto_raw_inputs ? "auto_raw" : "strict")
            << " | obj=" << args.objective
            << " | byp=" << args.byproduct
            << " | tol=" << detail::formatDouble(req.simplicity_tolerance * 100.0, 1) << "%"
            << " | milp=" << (genRes.stats.milp_solver_name.empty() ? "NONE" : genRes.stats.milp_solver_name)
            << ":" << generatorMilpStatusToString(genRes.stats.milp_status) << "\n";
        out << "Cone: back=" << genRes.stats.backward_cone_recipes
            << " fwd=" << genRes.stats.forward_cone_recipes
            << " final=" << genRes.stats.final_cone_recipes
            << " enrich=" << genRes.stats.recycling_enrichment_recipes
            << " cand=" << genRes.stats.evaluated_candidates
            << " milp_cand=" << genRes.stats.milp_surviving_candidates
            << " large_cone=" << (genRes.stats.large_cone_mode ? "yes" : "no") << "\n";
        out << "Timing (ms): idx=" << detail::formatDouble(genRes.stats.index_time_ms, 1)
            << " prune=" << detail::formatDouble(genRes.stats.prune_time_ms, 1)
            << " eval=" << detail::formatDouble(genRes.stats.eval_time_ms, 1)
            << " lp=" << detail::formatDouble(genRes.stats.lp_time_ms, 1)
            << " milp=" << detail::formatDouble(genRes.stats.milp_time_ms, 1)
            << " synth=" << detail::formatDouble(genRes.stats.synthesize_time_ms, 1)
            << " layout=" << detail::formatDouble(genRes.stats.layout_time_ms, 1)
            << " total=" << detail::formatDouble(genRes.stats.total_time_ms, 1) << "\n";

        if (genRes.status == GeneratorStatus::Success) {
            out << "Summary: " << genRes.active_recipes.size() << " active recipes | "
                << static_cast<int64_t>(std::llround(genRes.total_built_machines)) << " built ("
                << detail::formatDouble(genRes.total_machines, 3) << " eff.) machines | "
                << "tiny=" << tinyNodes << " | "
                << "overhead=+" << detail::formatDouble(genRes.primary_overhead_pct, 2) << "% | "
                << "wysiwyg=" << (genRes.wysiwyg_verified ? "OK" : "MISMATCH")
                << " (max_err=" << std::scientific << std::setprecision(2)
                << genRes.wysiwyg_max_rel_error << std::fixed << ")\n";

            if (!genRes.total_metrics.empty()) {
                bool anyMetric = false;
                for (const auto& mt : genRes.total_metrics) {
                    if (!mt.has_value) continue;
                    if (!anyMetric) {
                        out << "Metrics:";
                        anyMetric = true;
                    } else {
                        out << " |";
                    }
                    const gamedata::MetricDef* mdef = pkg->findMetric(mt.metric_id);
                    const std::string lbl = (mdef && !mdef->label.empty()) ? mdef->label : mt.metric_id;
                    const std::string unit = mdef ? mdef->unit : std::string{};
                    const double val = mt.split_sign ? mt.net_sum : mt.value;
                    out << " " << lbl << "=" << detail::formatDouble(val, 2);
                    if (!unit.empty()) out << " " << unit;
                    if (mt.split_sign && (mt.positive_sum > 1e-9 && mt.negative_sum < -1e-9)) {
                        out << " (+" << detail::formatDouble(mt.positive_sum, 2)
                            << "/" << detail::formatDouble(mt.negative_sum, 2) << ")";
                    }
                }
                if (anyMetric) out << "\n";
            }

            if (!genRes.produced_targets.empty()) {
                out << "\nTargets:\n";
                for (const auto& t : genRes.produced_targets) {
                    out << "  " << t.resource_id << ": "
                        << detail::formatDouble(detail::toDisplayRate(*pkg, t.resource_id, t.rate_per_s, dispUnit), 3)
                        << detail::rateSuffixFor(*pkg, t.resource_id, dispUnit)
                        << (t.is_coproduct ? " [auto]" : "") << "\n";
                }
            }

            if (!genRes.used_inputs.empty()) {
                out << "\nUsed Inputs (" << genRes.used_inputs.size() << "):\n";
                for (const auto& inp : genRes.used_inputs) {
                    out << "  " << inp.resource_id << ": "
                        << detail::formatDouble(detail::toDisplayRate(*pkg, inp.resource_id, inp.rate_per_s, dispUnit), 3)
                        << detail::rateSuffixFor(*pkg, inp.resource_id, dispUnit)
                        << (inp.is_natural_raw ? " [raw]" : "") << "\n";
                }
            }

            if (!genRes.excess_byproducts.empty()) {
                out << "\nExcess Byproducts (" << genRes.excess_byproducts.size() << "):\n";
                for (const auto& ex : genRes.excess_byproducts) {
                    out << "  " << ex.resource_id << ": "
                        << detail::formatDouble(detail::toDisplayRate(*pkg, ex.resource_id, ex.rate_per_s, dispUnit), 3)
                        << detail::rateSuffixFor(*pkg, ex.resource_id, dispUnit) << "\n";
                }
            }

            if (!genRes.active_recipes.empty()) {
                std::vector<GeneratorActiveRecipeSummary> sorted = genRes.active_recipes;
                std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) {
                    if (a.machine_count != b.machine_count) return a.machine_count > b.machine_count;
                    return a.recipe_id < b.recipe_id;
                });
                out << "\nActive Recipes (" << sorted.size() << "):\n";
                for (const auto& ar : sorted) {
                    const int64_t built = (ar.machine_count > 1e-9)
                        ? static_cast<int64_t>(std::ceil(std::max(0.0, ar.machine_count - 1e-6)))
                        : 0;
                    out << "  " << std::setw(4) << built << " built ("
                        << std::setw(8) << detail::formatDouble(ar.machine_count, 3) << " eff) | "
                        << ar.recipe_id << "  [" << ar.machine_id;
                    if (genRes.preview_graph) {
                        if (const Node* node = genRes.preview_graph->getNode(ar.graph_node_id)) {
                            const gamedata::Machine* mach = pkg->findMachine(ar.machine_id);
                            const gamedata::Profile* prof = mach ? pkg->findProfile(mach->profile) : nullptr;
                            if (prof != nullptr) {
                                for (const std::string& pid : prof->params) {
                                    const gamedata::ParameterDef* pdef = pkg->findParameter(pid);
                                    if (!pdef || pdef->type != gamedata::ParameterType::Enum) continue;
                                    const bool showParam =
                                        req.auto_enum_params.count(pid) > 0 ||
                                        req.default_param_overrides.count(pid) > 0 ||
                                        isPackAutoTierEnumParam(*pkg, *pdef, resolvedGlobals);
                                    if (!showParam) continue;
                                    auto pit = node->params.find(pid);
                                    if (pit != node->params.end() && pit->second.isString()) {
                                        out << " | " << pid << "=" << pit->second.asString();
                                    }
                                }
                            }
                        }
                    }
                    out << "]\n";
                }
            }

            if (!savedPathStr.empty()) {
                out << "\nSaved project: " << savedPathStr << "\n";
            }
        } else if (genRes.status == GeneratorStatus::Infeasible) {
            out << "\nInfeasible (Tier " << genRes.infeasibility.tier
                << ", max_saturation=" << detail::formatDouble(genRes.infeasibility.max_achievable_saturation * 100.0, 2)
                << "%):\n";
            for (const auto& d : genRes.infeasibility.diagnostics) {
                out << "  - " << d.summary << "\n";
                if (!d.detail.empty()) {
                    out << "    " << d.detail << "\n";
                }
                for (const auto& f : d.fixes) {
                    out << "    [Fix] " << f.label << "\n";
                }
            }
        } else if (!genRes.error_message.empty()) {
            out << "Error: " << genRes.error_message << "\n";
        }

        if (genRes.cone_trace.has_value()) {
            const auto& ct = *genRes.cone_trace;
            out << "\nCone Trace:\n";
            out << "  large_cone_mode=" << (ct.large_cone_mode ? "true" : "false")
                << " stratified_hubs=" << ct.stratified_hub_resources
                << " max_target_dist=" << ct.max_target_dist
                << " unreached_targets_in_fwd_bfs=" << ct.unreached_targets_in_fwd_bfs << "\n";
            out << "  zero_dist_recipes=" << ct.zero_dist_recipe_count
                << " (param_only=" << ct.zero_dist_param_only_recipe_count << ")\n";
            out << "  lp_matrix: rows=" << ct.lp_row_count
                << " cols=" << ct.lp_col_count
                << " row_scale=[" << std::scientific << std::setprecision(2)
                << ct.lp_min_row_scale << ", " << ct.lp_max_row_scale << "]"
                << " col_scale=[" << ct.lp_min_col_scale << ", " << ct.lp_max_col_scale << "]\n" << std::fixed;
            if (!ct.target_dists.empty()) {
                out << "  target_dists:";
                for (const auto& td : ct.target_dists) {
                    out << " " << td.resource_id << "="
                        << (td.reachable ? std::to_string(td.dist) : "INF");
                }
                out << "\n";
            }
            if (!ct.zero_dist_recipes_sample.empty()) {
                out << "  zero_dist_recipes_sample (first " << ct.zero_dist_recipes_sample.size() << "):\n";
                for (const auto& r : ct.zero_dist_recipes_sample) {
                    out << "    " << r.recipe_id
                        << " (mand_in=" << r.mandatory_input_count
                        << " param_in=" << r.param_input_group_count
                        << " static_in=" << r.static_input_count << ")\n";
                }
            }
        }
    }

    if (genRes.status == GeneratorStatus::Success) return 0;
    if (genRes.status == GeneratorStatus::Infeasible) return 1;
    return 2;
}

} // namespace generate_tool
