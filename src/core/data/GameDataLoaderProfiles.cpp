#include "core/data/GameDataLoaderInternal.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace gamedata::loader_detail {

// ========================================================================
// Stage 6: Profiles (§4.1–§4.3)
// ========================================================================

bool PackageLoader::compileProfileMetricEntry(
    const std::string& metric_id,
    const json& entry_j,
    const std::string& file,
    const std::string& ptr,
    const expr::CompileEnv& base_env,
    ProfileMetricEntry& out_entry,
    std::string& out_cascade_root) {
    if (!entry_j.is_object()) {
        addError("V-STRUCT-2", file, ptr,
                 "expected object for metric entry, got " + jsonTypeName(entry_j));
        return false;
    }
    static const std::vector<std::string> kMetricEntryKeys = {
        "enabled", "notes", "per_craft", "per_machine", "value"
    };
    bool ok = checkAllowedKeys(entry_j, file, ptr, kMetricEntryKeys);

    int form_count = 0;
    if (entry_j.contains("per_machine")) ++form_count;
    if (entry_j.contains("per_craft")) ++form_count;
    if (entry_j.contains("value")) ++form_count;

    if (form_count != 1) {
        addError("V-PROF-3", file, ptr,
                 "give exactly one of per_machine, per_craft, value", 0, 0, metric_id);
        return false;
    }

    out_entry.metric_id = metric_id;
    out_entry.enabled.is_present = true;
    out_entry.enabled.is_literal = true;
    out_entry.enabled.literal_value = true;

    if (entry_j.contains("enabled")) {
        const json& en_j = entry_j["enabled"];
        std::string en_ptr = ptr + "/enabled";
        if (en_j.is_boolean()) {
            out_entry.enabled.is_literal = true;
            out_entry.enabled.literal_value = en_j.get<bool>();
        } else if (en_j.is_string()) {
            out_entry.enabled.is_literal = false;
            out_entry.enabled.expr_src = en_j.get<std::string>();
            expr::CompileEnv env = base_env;
            env.context = expr::ExprContext::PreSolveAfterCraftTime;
            expr::CompileResult res = expr::compile(
                out_entry.enabled.expr_src, env, expr::ExpectedType::Bool);
            if (!res.ok) {
                if (auto cause = findSecondaryCompileCause(res.error)) {
                    setCause(out_cascade_root, *cause);
                    return false;
                }
                addCompileError(res.error, file, en_ptr);
                ok = false;
            } else if (auto cause = findFailedEntityCause(res.expr)) {
                setCause(out_cascade_root, *cause);
                return false;
            } else {
                recordExprUsage(res.expr);
                out_entry.enabled.compiled_expr = std::move(res.expr);
            }
        } else {
            addError("V-STRUCT-2", file, en_ptr,
                     "expected bool or expression string for 'enabled', got " + jsonTypeName(en_j));
            ok = false;
        }
    }

    const char* form_key = "per_machine";
    expr::ExprContext form_ctx = expr::ExprContext::PreSolveAfterCraftTime;
    if (entry_j.contains("per_machine")) {
        out_entry.form = MetricFormKind::PerMachine;
        form_key = "per_machine";
        form_ctx = expr::ExprContext::PreSolveAfterCraftTime;
    } else if (entry_j.contains("per_craft")) {
        out_entry.form = MetricFormKind::PerCraft;
        form_key = "per_craft";
        form_ctx = expr::ExprContext::PreSolveAfterCraftTime;
    } else {
        out_entry.form = MetricFormKind::Value;
        form_key = "value";
        form_ctx = expr::ExprContext::PostSolveMetricValue;
    }

    const json& form_j = entry_j[form_key];
    std::string form_ptr = ptr + "/" + form_key;
    if (form_j.is_number()) {
        double d = form_j.get<double>();
        if (!std::isfinite(d)) {
            addError("V-NUM-1", file, form_ptr, "metric value must be finite");
            return false;
        }
        out_entry.expr_src = formatDoubleLiteral(d);
    } else if (form_j.is_string()) {
        out_entry.expr_src = form_j.get<std::string>();
    } else {
        addError("V-STRUCT-2", file, form_ptr,
                 std::string("expected expression string for '") + form_key + "', got " +
                     jsonTypeName(form_j));
        return false;
    }

    expr::CompileEnv env = base_env;
    env.context = form_ctx;
    expr::CompileResult res = expr::compile(
        out_entry.expr_src, env, expr::ExpectedType::Number);
    if (!res.ok) {
        if (auto cause = findSecondaryCompileCause(res.error)) {
            setCause(out_cascade_root, *cause);
            return false;
        }
        addCompileError(res.error, file, form_ptr);
        ok = false;
    } else if (auto cause = findFailedEntityCause(res.expr)) {
        setCause(out_cascade_root, *cause);
        return false;
    } else {
        recordExprUsage(res.expr);
        out_entry.compiled_expr = std::move(res.expr);
    }

    return ok && out_cascade_root.empty();
}

Profile PackageLoader::makeBuiltinDefaultProfile() {
    Profile p;
    p.id = "default";
    p.craft_time_expr = "recipe.time / machine.speed";
    p.input_amount_expr = "port.amount * port.chance";
    p.output_amount_expr = "port.amount * port.chance";
    p.port_enabled.is_present = true;
    p.port_enabled.is_literal = true;
    p.port_enabled.literal_value = true;
    p.port_enabled.expr_src = "true";
    return p;
}

void PackageLoader::runStage6() {
    // Ensure built-in "default" profile is in raw profiles if not explicitly defined
    if (m_rawProfiles.find("default") == m_rawProfiles.end()) {
        json def_j = {
            {"params", json::array()},
            {"let", json::object()},
            {"requires", json::array()},
            {"craft_time", "recipe.time / machine.speed"},
            {"input_amount", "port.amount * port.chance"},
            {"output_amount", "port.amount * port.chance"},
            {"port_enabled", "true"},
            {"extra_ports", json::array()},
            {"metrics", json::object()}
        };
        m_profileOrder.insert(m_profileOrder.begin(), "default");
        m_rawProfiles.emplace("default", RawEntry{"<builtin>", "/profiles/default", std::move(def_j)});
    }

    static const std::vector<std::string> kProfileKeys = {
        "complexity_weight", "craft_time", "extends", "extra_ports", "icon_badge",
        "icon_param", "input_amount", "input_enabled", "let", "metrics",
        "node_view", "notes", "output_amount", "output_enabled", "params",
        "port_enabled", "recipe_visible_if", "requires", "visible_if"
    };

    // 1. Validate profile IDs, object structure, and extends graph (V-PROF-1, V-PROF-2)
    std::unordered_map<std::string, std::string> parent_of;
    std::unordered_map<std::string, std::vector<std::string>> extends_deps;

    for (const std::string& pid : m_profileOrder) {
        EntityScope entity_scope(m_currentEntity, "profile:" + pid);
        const RawEntry& raw = m_rawProfiles.at(pid);
        bool ok = true;
        if (!expr::isValidSlugId(pid)) {
            addError("V-ID-1", raw.file, raw.json_pointer,
                     "invalid profile id '" + pid + "' (must match [a-z0-9_-]+)", 0, 0, pid);
            ok = false;
        }
        if (!raw.value.is_object()) {
            addError("V-STRUCT-2", raw.file, raw.json_pointer,
                     "expected object for profile, got " + jsonTypeName(raw.value));
            m_failedProfiles.insert(pid);
            markDropped("profiles", pid);
            continue;
        }
        if (!checkAllowedKeys(raw.value, raw.file, raw.json_pointer, kProfileKeys)) {
            ok = false;
        }

        std::string ext;
        if (raw.value.contains("extends")) {
            if (!raw.value["extends"].is_string()) {
                addError("V-STRUCT-2", raw.file, raw.json_pointer + "/extends",
                         "expected string for 'extends', got " + jsonTypeName(raw.value["extends"]));
                ok = false;
            } else {
                ext = raw.value["extends"].get<std::string>();
            }
        } else if (pid != "default") {
            ext = "default";
        }

        if (!ok) {
            m_failedProfiles.insert(pid);
            markDropped("profiles", pid);
            continue;
        }

        parent_of[pid] = ext;
        if (ext.empty()) {
            extends_deps[pid] = {};
        } else {
            extends_deps[pid] = {ext};
        }
    }

    // Check for unknown extends target (V-PROF-1)
    bool changed = true;
    while (changed) {
        changed = false;
        for (auto it = extends_deps.begin(); it != extends_deps.end();) {
            const std::string& pid = it->first;
            const auto& deps = it->second;
            if (!deps.empty()) {
                const std::string& parent_id = deps[0];
                if (m_failedProfiles.count(parent_id)) {
                    recordCascadeDrop("profile", pid, "profile:" + parent_id);
                    m_failedProfiles.insert(pid);
                    markDropped("profiles", pid);
                    it = extends_deps.erase(it);
                    changed = true;
                    continue;
                }
                if (m_rawProfiles.find(parent_id) == m_rawProfiles.end()) {
                    EntityScope entity_scope(m_currentEntity, "profile:" + pid);
                    const RawEntry& raw = m_rawProfiles.at(pid);
                    addError("V-PROF-1", raw.file, raw.json_pointer + "/extends",
                             "unknown profile '" + parent_id + "'", 0, 0, parent_id);
                    m_failedProfiles.insert(pid);
                    markDropped("profiles", pid);
                    it = extends_deps.erase(it);
                    changed = true;
                    continue;
                }
            }
            ++it;
        }
    }

    // Check for extends cycles (V-PROF-2)
    expr::DependencyOrderResult prof_order = expr::resolveDependencyOrder(extends_deps);
    if (!prof_order.ok) {
        std::string cycle_root;
        if (!prof_order.cycled_nodes.empty()) {
            const std::string& first_cycled = prof_order.cycled_nodes.front();
            cycle_root = "profile:" + first_cycled;
            EntityScope entity_scope(m_currentEntity, cycle_root);
            const RawEntry& raw = m_rawProfiles.at(first_cycled);
            addError("V-PROF-2", raw.file, raw.json_pointer + "/extends",
                     "inheritance " + prof_order.cycle_message, 0, 0, first_cycled);
        }
        for (const std::string& cp : prof_order.cycled_nodes) {
            if (!cycle_root.empty() && ("profile:" + cp) != cycle_root) {
                recordCascadeDrop("profile", cp, cycle_root);
            }
            m_failedProfiles.insert(cp);
            markDropped("profiles", cp);
        }
        for (const std::string& dp : prof_order.downstream_of_cycle) {
            if (!cycle_root.empty()) {
                recordCascadeDrop("profile", dp, cycle_root);
            }
            m_failedProfiles.insert(dp);
            markDropped("profiles", dp);
        }
    }

    // 2. Resolve inheritance and compile each profile in topological order
    expr::CompileEnv base_env = buildBaseCompileEnv();
    std::unordered_map<std::string, json> merged_profile_json;
    std::unordered_map<std::string, Profile> valid_profiles_map;

    for (const std::string& pid : prof_order.order) {
        EntityScope entity_scope(m_currentEntity, "profile:" + pid);
        const RawEntry& raw = m_rawProfiles.at(pid);
        const std::string& parent_id = parent_of[pid];
        if (!parent_id.empty() && m_failedProfiles.count(parent_id)) {
            recordCascadeDrop("profile", pid, "profile:" + parent_id);
            m_failedProfiles.insert(pid);
            markDropped("profiles", pid);
            continue;
        }

        Profile prof = (parent_id.empty())
            ? makeBuiltinDefaultProfile()
            : valid_profiles_map.at(parent_id);
        prof.id = pid;
        prof.extends = parent_id;

        std::string cascade_root;
        const size_t errors_before = m_report.errors.size();
        if (mergeAndCompileProfile(prof, raw, base_env, cascade_root) && cascade_root.empty()) {
            valid_profiles_map.emplace(pid, std::move(prof));
        } else {
            if (!cascade_root.empty() && m_report.errors.size() == errors_before) {
                recordCascadeDrop("profile", pid, cascade_root);
            }
            m_failedProfiles.insert(pid);
            markDropped("profiles", pid);
        }
    }

    for (const std::string& pid : m_profileOrder) {
        auto it = valid_profiles_map.find(pid);
        if (it != valid_profiles_map.end()) {
            if (it->second.visible_if.is_present || it->second.recipe_visible_if.is_present) {
                m_pkg.has_entity_visibility = true;
            }
            m_pkg.profile_index[pid] = m_pkg.profiles.size();
            m_pkg.profiles.push_back(std::move(it->second));
        }
    }
}

bool PackageLoader::isDisplayableScalarType(const expr::ExprType& t) {
    return t.kind == expr::ValueKind::Number ||
           t.kind == expr::ValueKind::Bool ||
           t.kind == expr::ValueKind::String;
}

bool PackageLoader::validateIconEnumParamRef(
    const std::string& param_id,
    const std::vector<std::string>& prof_params,
    const std::string& prof_id,
    const std::string& file,
    const std::string& ptr,
    std::string& out_cascade_root) {
    if (m_failedParameters.count(param_id)) {
        setCause(out_cascade_root, "parameter:" + param_id);
        return false;
    }
    const ParameterDef* pdef = m_pkg.findParameter(param_id);
    if (pdef == nullptr) {
        std::vector<std::string> cands = prof_params;
        if (cands.empty()) {
            for (const auto& p : m_pkg.parameters) cands.push_back(p.id);
        }
        std::string msg = "unknown parameter '" + param_id + "'";
        if (auto sug = expr::findBestSuggestion(param_id, cands, &m_suggestionBudget)) {
            msg += " (did you mean '" + *sug + "'?)";
        }
        addError("V-UI-1", file, ptr, std::move(msg), 0, 0, param_id);
        return false;
    }
    if (std::find(prof_params.begin(), prof_params.end(), param_id) == prof_params.end()) {
        std::string msg = "parameter '" + param_id + "' is not listed in profile '" + prof_id + "' params";
        if (auto sug = expr::findBestSuggestion(param_id, prof_params, &m_suggestionBudget)) {
            msg += " (did you mean '" + *sug + "'?)";
        }
        addError("V-UI-1", file, ptr, std::move(msg), 0, 0, param_id);
        return false;
    }
    if (pdef->type != ParameterType::Enum) {
        addError("V-UI-1", file, ptr,
                 "parameter '" + param_id + "' must be of type 'enum' for icon_param/icon_badge, got '" +
                     parameterTypeToString(pdef->type) + "'",
                 0, 0, param_id);
        return false;
    }
    return true;
}

bool PackageLoader::compileIconBadgeVisibleIf(
    const json& parent_obj,
    const expr::CompileEnv* prof_env,
    const std::string& file,
    const std::string& ptr,
    BoolOrExpr& out_be,
    std::string& out_cascade_root) {
    out_be = BoolOrExpr{};
    if (!parent_obj.contains("visible_if")) {
        return true;
    }
    const json& vj = parent_obj["visible_if"];
    if (vj.is_boolean()) {
        out_be.is_present = true;
        out_be.is_literal = true;
        out_be.literal_value = vj.get<bool>();
        out_be.expr_src = out_be.literal_value ? "true" : "false";
        return true;
    }
    if (!vj.is_string()) {
        addError("V-STRUCT-2", file, ptr,
                 "expected bool or expression string for 'visible_if', got " + jsonTypeName(vj));
        return false;
    }
    out_be.is_present = true;
    out_be.is_literal = false;
    out_be.expr_src = vj.get<std::string>();

    if (prof_env == nullptr) {
        return true;
    }
    expr::CompileEnv env = *prof_env;
    env.context = expr::ExprContext::PreSolveLet;
    expr::CompileResult res = expr::compile(out_be.expr_src, env, expr::ExpectedType::Bool);
    if (!res.ok) {
        if (auto cause = findSecondaryCompileCause(res.error)) {
            setCause(out_cascade_root, *cause);
            return false;
        }
        std::string rule =
            (res.error.rule_id == "V-EXPR-3" || res.error.rule_id == "V-EXPR-4")
                ? "V-UI-1"
                : res.error.rule_id;
        addCompileError(res.error, file, ptr, rule);
        return false;
    }
    if (auto cause = findFailedEntityCause(res.expr)) {
        setCause(out_cascade_root, *cause);
        return false;
    }
    for (const std::string& rp : res.expr.referenced_params) {
        const ParameterDef* pdef = m_pkg.findParameter(rp);
        if (pdef != nullptr && pdef->uses_port_in_static) {
            addError("V-PROF-4", file, ptr,
                     "port-bound parameter '" + rp + "' cannot be used in icon_badge visible_if",
                     0, 0, rp);
            return false;
        }
    }
    recordExprUsage(res.expr);
    out_be.compiled_expr = std::move(res.expr);
    return true;
}

bool PackageLoader::parseAndValidateIconParamAndBadge(
    const json& obj,
    const std::vector<std::string>* prof_params,
    const std::string& prof_id,
    const expr::CompileEnv* prof_env,
    const std::string& file,
    const std::string& base_ptr,
    std::optional<std::string>& in_out_icon_param,
    bool* out_icon_param_overridden,
    std::vector<IconBadgeDef>& in_out_icon_badges,
    bool* out_icon_badge_overridden,
    std::string& out_cascade_root) {
    bool ok = true;

    if (obj.contains("icon_param")) {
        if (out_icon_param_overridden != nullptr) {
            *out_icon_param_overridden = true;
        }
        const json& ip = obj["icon_param"];
        const std::string ptr = base_ptr + "/icon_param";
        if (ip.is_null()) {
            in_out_icon_param = std::nullopt;
        } else if (!ip.is_string()) {
            addError("V-STRUCT-2", file, ptr,
                     "expected string or null for 'icon_param', got " + jsonTypeName(ip));
            ok = false;
        } else {
            std::string pid = ip.get<std::string>();
            if (prof_params != nullptr) {
                if (validateIconEnumParamRef(pid, *prof_params, prof_id, file, ptr, out_cascade_root)) {
                    in_out_icon_param = std::move(pid);
                } else {
                    ok = false;
                }
            }
        }
    }

    if (obj.contains("icon_badge")) {
        if (out_icon_badge_overridden != nullptr) {
            *out_icon_badge_overridden = true;
        }
        const json& ib = obj["icon_badge"];
        const std::string ptr = base_ptr + "/icon_badge";

        auto parseSingleBadge = [&](const json& bj, const std::string& bptr, IconBadgeDef& outBadge) -> bool {
            static const std::vector<std::string> kIconBadgeKeys = {
                "icon_only", "notes", "param", "position", "visible_if"
            };
            bool bok = checkAllowedKeys(bj, file, bptr, kIconBadgeKeys);
            if (!bj.contains("param")) {
                addError("V-UI-1", file, bptr + "/param", "icon_badge requires 'param'");
                bok = false;
            } else if (!bj["param"].is_string()) {
                addError("V-STRUCT-2", file, bptr + "/param",
                         "expected string for 'icon_badge.param', got " + jsonTypeName(bj["param"]));
                bok = false;
            } else {
                std::string pid = bj["param"].get<std::string>();
                if (prof_params != nullptr) {
                    if (validateIconEnumParamRef(pid, *prof_params, prof_id, file, bptr + "/param", out_cascade_root)) {
                        outBadge.param = std::move(pid);
                    } else {
                        bok = false;
                    }
                }
            }

            if (bj.contains("position")) {
                if (!bj["position"].is_string()) {
                    addError("V-STRUCT-2", file, bptr + "/position",
                             "expected string for 'icon_badge.position', got " + jsonTypeName(bj["position"]));
                    bok = false;
                } else {
                    std::string pos_str = bj["position"].get<std::string>();
                    auto pos_opt = iconBadgePositionFromString(pos_str);
                    if (!pos_opt.has_value()) {
                        addError("V-UI-1", file, bptr + "/position",
                                 "invalid icon_badge position '" + pos_str +
                                     "' (expected 'top_left', 'top_right', 'bottom_left', or 'bottom_right')",
                                 0, 0, pos_str);
                        bok = false;
                    } else {
                        outBadge.position = *pos_opt;
                    }
                }
            }
            if (bj.contains("icon_only")) {
                if (!bj["icon_only"].is_boolean()) {
                    addError("V-STRUCT-2", file, bptr + "/icon_only",
                             "expected bool for 'icon_badge.icon_only', got " + jsonTypeName(bj["icon_only"]));
                    bok = false;
                } else {
                    outBadge.icon_only = bj["icon_only"].get<bool>();
                }
            }
            if (bj.contains("notes") && bj["notes"].is_string()) {
                outBadge.notes = bj["notes"].get<std::string>();
            }
            if (!compileIconBadgeVisibleIf(
                    bj, prof_env, file, bptr + "/visible_if", outBadge.visible_if, out_cascade_root)) {
                bok = false;
            }
            return bok;
        };

        if (ib.is_null()) {
            in_out_icon_badges.clear();
        } else if (ib.is_object()) {
            IconBadgeDef badge;
            if (parseSingleBadge(ib, ptr, badge)) {
                in_out_icon_badges.clear();
                in_out_icon_badges.push_back(std::move(badge));
            } else {
                ok = false;
            }
        } else if (ib.is_array()) {
            std::vector<IconBadgeDef> parsedBadges;
            std::unordered_set<int> seenPositions;
            bool arr_ok = true;
            for (size_t i = 0; i < ib.size(); ++i) {
                const std::string bptr = ptr + "/" + std::to_string(i);
                if (!ib[i].is_object()) {
                    addError("V-STRUCT-2", file, bptr,
                             "expected object for icon_badge entry, got " + jsonTypeName(ib[i]));
                    arr_ok = false;
                    continue;
                }
                IconBadgeDef badge;
                if (!parseSingleBadge(ib[i], bptr, badge)) {
                    arr_ok = false;
                    if (!out_cascade_root.empty()) return false;
                    continue;
                }
                if (!seenPositions.insert(static_cast<int>(badge.position)).second) {
                    addError("V-UI-1", file, bptr + "/position",
                             std::string("duplicate icon_badge position '") +
                                 iconBadgePositionToString(badge.position) + "'",
                             0, 0, iconBadgePositionToString(badge.position));
                    arr_ok = false;
                    continue;
                }
                parsedBadges.push_back(std::move(badge));
            }
            if (arr_ok) {
                in_out_icon_badges = std::move(parsedBadges);
            } else {
                ok = false;
            }
        } else {
            addError("V-STRUCT-2", file, ptr,
                     "expected object, array, or null for 'icon_badge', got " + jsonTypeName(ib));
            ok = false;
        }
    }

    return ok;
}

bool PackageLoader::recompileInheritedIconBadges(
    Profile& prof,
    const expr::CompileEnv& prof_env,
    const std::string& file,
    const std::string& base_ptr,
    std::string& out_cascade_root) {
    bool ok = true;
    for (size_t i = 0; i < prof.icon_badges.size(); ++i) {
        auto& b = prof.icon_badges[i];
        if (b.visible_if.is_present && !b.visible_if.is_literal) {
            const std::string bptr = (prof.icon_badges.size() == 1)
                ? (base_ptr + "/icon_badge/visible_if")
                : (base_ptr + "/icon_badge/" + std::to_string(i) + "/visible_if");
            json fake = {{"visible_if", b.visible_if.expr_src}};
            if (!compileIconBadgeVisibleIf(fake, &prof_env, file, bptr, b.visible_if, out_cascade_root)) {
                ok = false;
                if (!out_cascade_root.empty()) return false;
            }
        }
    }
    return ok;
}

bool PackageLoader::compileNodeViewDisplayExpr(
    const std::string& src,
    const expr::CompileEnv& prof_env,
    const std::string& file,
    const std::string& ptr,
    expr::CompiledExpr& out_compiled,
    std::string& out_cascade_root) {
    expr::CompileEnv env = prof_env;
    env.context = expr::ExprContext::PostSolveMetricValue;
    expr::CompileResult res = expr::compile(src, env, expr::ExpectedType::Any);
    if (!res.ok) {
        if (auto cause = findSecondaryCompileCause(res.error)) {
            setCause(out_cascade_root, *cause);
            return false;
        }
        std::string rule = (res.error.rule_id == "V-EXPR-4") ? "V-UI-3" : res.error.rule_id;
        addCompileError(res.error, file, ptr, rule);
        return false;
    }
    if (auto cause = findFailedEntityCause(res.expr)) {
        setCause(out_cascade_root, *cause);
        return false;
    }
    if (!isDisplayableScalarType(res.expr.type)) {
        addError("V-UI-3", file, ptr,
                 "node_view expression must evaluate to number, bool, or string, got " +
                     res.expr.type.toString());
        return false;
    }
    for (const std::string& rp : res.expr.referenced_params) {
        const ParameterDef* pdef = m_pkg.findParameter(rp);
        if (pdef != nullptr && pdef->uses_port_in_static) {
            addError("V-PROF-4", file, ptr,
                     "port-bound parameter '" + rp + "' cannot be used in node_view",
                     0, 0, rp);
            return false;
        }
    }
    recordExprUsage(res.expr);
    out_compiled = std::move(res.expr);
    return true;
}

bool PackageLoader::compileNodeViewVisibleIf(
    const json& parent_obj,
    const expr::CompileEnv& prof_env,
    const std::string& file,
    const std::string& ptr,
    BoolOrExpr& out_be,
    std::string& out_cascade_root) {
    out_be = BoolOrExpr{};
    if (!parent_obj.contains("visible_if")) {
        return true;
    }
    const json& vj = parent_obj["visible_if"];
    if (vj.is_boolean()) {
        out_be.is_present = true;
        out_be.is_literal = true;
        out_be.literal_value = vj.get<bool>();
        out_be.expr_src = out_be.literal_value ? "true" : "false";
        return true;
    }
    if (!vj.is_string()) {
        addError("V-STRUCT-2", file, ptr,
                 "expected bool or expression string for 'visible_if', got " + jsonTypeName(vj));
        return false;
    }
    out_be.is_present = true;
    out_be.is_literal = false;
    out_be.expr_src = vj.get<std::string>();

    expr::CompileEnv env = prof_env;
    env.context = expr::ExprContext::PostSolveMetricValue;
    expr::CompileResult res = expr::compile(out_be.expr_src, env, expr::ExpectedType::Bool);
    if (!res.ok) {
        if (auto cause = findSecondaryCompileCause(res.error)) {
            setCause(out_cascade_root, *cause);
            return false;
        }
        std::string rule = (res.error.rule_id == "V-EXPR-4") ? "V-UI-3" : res.error.rule_id;
        addCompileError(res.error, file, ptr, rule);
        return false;
    }
    if (auto cause = findFailedEntityCause(res.expr)) {
        setCause(out_cascade_root, *cause);
        return false;
    }
    for (const std::string& rp : res.expr.referenced_params) {
        const ParameterDef* pdef = m_pkg.findParameter(rp);
        if (pdef != nullptr && pdef->uses_port_in_static) {
            addError("V-PROF-4", file, ptr,
                     "port-bound parameter '" + rp + "' cannot be used in node_view",
                     0, 0, rp);
            return false;
        }
    }
    recordExprUsage(res.expr);
    out_be.compiled_expr = std::move(res.expr);
    return true;
}

bool PackageLoader::parseAndCompileNodeView(
    Profile& prof,
    const json& nv_j,
    const expr::CompileEnv& prof_env,
    const std::string& file,
    const std::string& nv_ptr,
    std::string& out_cascade_root) {
    if (nv_j.is_null()) {
        prof.node_view = NodeViewDef{};
        return true;
    }
    if (!nv_j.is_object()) {
        addError("V-STRUCT-2", file, nv_ptr,
                 "expected object or null for 'node_view', got " + jsonTypeName(nv_j));
        return false;
    }

    static const std::vector<std::string> kNodeViewKeys = {
        "header_badges", "notes", "rows"
    };
    bool ok = checkAllowedKeys(nv_j, file, nv_ptr, kNodeViewKeys);

    // Start from inherited node_view so overriding header_badges or rows alone preserves the other
    NodeViewDef next = prof.node_view;
    if (nv_j.contains("notes") && nv_j["notes"].is_string()) {
        next.notes = nv_j["notes"].get<std::string>();
    }

    auto checkProfileParamRef = [&](const std::string& pid, const std::string& ptr) -> bool {
        if (m_failedParameters.count(pid)) {
            setCause(out_cascade_root, "parameter:" + pid);
            return false;
        }
        if (m_pkg.findParameter(pid) == nullptr ||
            std::find(prof.params.begin(), prof.params.end(), pid) == prof.params.end()) {
            std::string msg = "unknown or unlisted parameter '" + pid + "' in profile '" +
                              prof.id + "' node_view";
            if (auto sug = expr::findBestSuggestion(pid, prof.params, &m_suggestionBudget)) {
                msg += " (did you mean '" + *sug + "'?)";
            }
            addError("V-UI-3", file, ptr, std::move(msg), 0, 0, pid);
            return false;
        }
        return true;
    };

    auto parseBadgeIconRef = [&](const std::string& raw,
                                 const std::string& ptr,
                                 BadgeIconRefKind& out_kind,
                                 std::string& out_id) -> bool {
        out_kind = BadgeIconRefKind::None;
        out_id.clear();
        std::string ns;
        std::string target;
        const size_t colon = raw.find(':');
        if (colon != std::string::npos) {
            ns = raw.substr(0, colon);
            target = raw.substr(colon + 1);
        } else {
            ns = "ui";
            target = raw;
        }
        if (ns == "ui") {
            if (m_pkg.findUiIcon(target) == nullptr) {
                std::vector<std::string> cands;
                cands.reserve(m_pkg.ui_icons.size());
                for (const auto& u : m_pkg.ui_icons) cands.push_back(u.id);
                std::string msg = "unknown ui_icon '" + target + "' in header_badge icon '" + raw + "'";
                if (auto sug = expr::findBestSuggestion(target, cands, &m_suggestionBudget)) {
                    msg += " (did you mean 'ui:" + *sug + "'?)";
                }
                addError("V-UI-3", file, ptr, std::move(msg), 0, 0, raw);
                return false;
            }
            out_kind = BadgeIconRefKind::Ui;
            out_id = std::move(target);
            return true;
        }
        if (ns == "resource") {
            if (m_failedResources.count(target)) {
                setCause(out_cascade_root, "resource:" + target);
                return false;
            }
            if (m_pkg.findResource(target) == nullptr) {
                std::vector<std::string> cands;
                cands.reserve(m_pkg.resources.size());
                for (const auto& r : m_pkg.resources) cands.push_back(r.id);
                std::string msg = "unknown resource '" + target + "' in header_badge icon '" + raw + "'";
                if (auto sug = expr::findBestSuggestion(target, cands, &m_suggestionBudget)) {
                    msg += " (did you mean 'resource:" + *sug + "'?)";
                }
                addError("V-UI-3", file, ptr, std::move(msg), 0, 0, raw);
                return false;
            }
            m_usedResources.insert(target);
            out_kind = BadgeIconRefKind::Resource;
            out_id = std::move(target);
            return true;
        }
        addError("V-UI-3", file, ptr,
                 "invalid header_badge icon '" + raw + "' (expected 'ui:<id>', 'resource:<id>', or a ui_icons id)",
                 0, 0, raw);
        return false;
    };

    if (nv_j.contains("header_badges")) {
        const json& arr = nv_j["header_badges"];
        const std::string arr_ptr = nv_ptr + "/header_badges";
        if (arr.is_null()) {
            next.has_header_badges = false;
            next.header_badges.clear();
        } else if (!arr.is_array()) {
            addError("V-STRUCT-2", file, arr_ptr,
                     "expected array or null for 'header_badges', got " + jsonTypeName(arr));
            ok = false;
        } else {
            next.has_header_badges = true;
            next.header_badges.clear();
            static const std::vector<std::string> kBadgeKeys = {
                "color", "expr", "format", "icon", "notes", "param", "setup", "tooltip", "visible_if"
            };
            for (size_t i = 0; i < arr.size(); ++i) {
                const json& bj = arr[i];
                const std::string bptr = arr_ptr + "/" + std::to_string(i);
                if (!bj.is_object()) {
                    addError("V-STRUCT-2", file, bptr,
                             "expected object for header_badge, got " + jsonTypeName(bj));
                    ok = false;
                    continue;
                }
                bool badge_ok = checkAllowedKeys(bj, file, bptr, kBadgeKeys);
                const int disc_count =
                    (bj.contains("param") ? 1 : 0) +
                    (bj.contains("setup") ? 1 : 0) +
                    (bj.contains("expr") ? 1 : 0);
                if (disc_count != 1) {
                    addError("V-UI-3", file, bptr,
                             "header_badge must specify exactly one of 'param', 'setup', or 'expr'");
                    ok = false;
                    continue;
                }

                NodeViewHeaderBadge badge;
                if (bj.contains("notes") && bj["notes"].is_string()) {
                    badge.notes = bj["notes"].get<std::string>();
                }

                if (bj.contains("param")) {
                    badge.kind = NodeViewBadgeKind::Param;
                    if (bj.contains("format")) {
                        addError("V-UI-3", file, bptr + "/format",
                                 "'format' is only valid on 'expr' header_badges");
                        badge_ok = false;
                    }
                    if (!bj["param"].is_string()) {
                        addError("V-STRUCT-2", file, bptr + "/param",
                                 "expected string for 'param', got " + jsonTypeName(bj["param"]));
                        badge_ok = false;
                    } else {
                        badge.param_id = bj["param"].get<std::string>();
                        if (!checkProfileParamRef(badge.param_id, bptr + "/param")) {
                            badge_ok = false;
                            if (!out_cascade_root.empty()) return false;
                        }
                    }
                } else if (bj.contains("setup")) {
                    badge.kind = NodeViewBadgeKind::Setup;
                    if (bj.contains("format")) {
                        addError("V-UI-3", file, bptr + "/format",
                                 "'format' is only valid on 'expr' header_badges");
                        badge_ok = false;
                    }
                    if (bj.contains("icon")) {
                        addError("V-UI-3", file, bptr + "/icon",
                                 "'icon' is not valid on 'setup' header_badges");
                        badge_ok = false;
                    }
                    if (bj.contains("color")) {
                        addError("V-UI-3", file, bptr + "/color",
                                 "'color' is not valid on 'setup' header_badges");
                        badge_ok = false;
                    }
                    if (bj.contains("tooltip")) {
                        addError("V-UI-3", file, bptr + "/tooltip",
                                 "'tooltip' is not valid on 'setup' header_badges");
                        badge_ok = false;
                    }
                    if (!bj["setup"].is_boolean()) {
                        addError("V-STRUCT-2", file, bptr + "/setup",
                                 "expected bool for 'setup', got " + jsonTypeName(bj["setup"]));
                        badge_ok = false;
                    } else if (!bj["setup"].get<bool>()) {
                        addError("V-UI-3", file, bptr + "/setup",
                                 "'setup' header_badge must be true");
                        badge_ok = false;
                    }
                } else {
                    badge.kind = NodeViewBadgeKind::Expr;
                    if (!bj["expr"].is_string()) {
                        addError("V-STRUCT-2", file, bptr + "/expr",
                                 "expected expression string for 'expr', got " + jsonTypeName(bj["expr"]));
                        badge_ok = false;
                    } else {
                        badge.expr_src = bj["expr"].get<std::string>();
                        if (!compileNodeViewDisplayExpr(
                                badge.expr_src, prof_env, file, bptr + "/expr",
                                badge.compiled_expr, out_cascade_root)) {
                            badge_ok = false;
                            if (!out_cascade_root.empty()) return false;
                        }
                    }
                    if (bj.contains("format")) {
                        if (!bj["format"].is_string()) {
                            addError("V-STRUCT-2", file, bptr + "/format",
                                     "expected string for 'format', got " + jsonTypeName(bj["format"]));
                            badge_ok = false;
                        } else {
                            badge.format = bj["format"].get<std::string>();
                        }
                    }
                }

                if (badge.kind != NodeViewBadgeKind::Setup) {
                    if (bj.contains("icon")) {
                        if (!bj["icon"].is_string()) {
                            addError("V-STRUCT-2", file, bptr + "/icon",
                                     "expected string for 'icon', got " + jsonTypeName(bj["icon"]));
                            badge_ok = false;
                        } else if (!parseBadgeIconRef(
                                       bj["icon"].get<std::string>(), bptr + "/icon",
                                       badge.icon_kind, badge.icon_id)) {
                            badge_ok = false;
                            if (!out_cascade_root.empty()) return false;
                        }
                    }
                    if (bj.contains("color")) {
                        if (!bj["color"].is_string()) {
                            addError("V-STRUCT-2", file, bptr + "/color",
                                     "expected string for 'color', got " + jsonTypeName(bj["color"]));
                            badge_ok = false;
                        } else {
                            std::string bcol = bj["color"].get<std::string>();
                            if (!isValidHexColor(bcol)) {
                                addError("V-UI-2", file, bptr + "/color",
                                         "invalid hex color '" + bcol + "' (expected '#RRGGBB')",
                                         0, 0, bcol);
                                badge_ok = false;
                            } else {
                                badge.color = std::move(bcol);
                            }
                        }
                    }
                    if (bj.contains("tooltip")) {
                        if (!bj["tooltip"].is_string()) {
                            addError("V-STRUCT-2", file, bptr + "/tooltip",
                                     "expected string for 'tooltip', got " + jsonTypeName(bj["tooltip"]));
                            badge_ok = false;
                        } else {
                            badge.tooltip = bj["tooltip"].get<std::string>();
                        }
                    }
                }

                if (!compileNodeViewVisibleIf(
                        bj, prof_env, file, bptr + "/visible_if",
                        badge.visible_if, out_cascade_root)) {
                    badge_ok = false;
                    if (!out_cascade_root.empty()) return false;
                }

                if (badge_ok) {
                    next.header_badges.push_back(std::move(badge));
                } else {
                    ok = false;
                }
            }
        }
    }

    if (nv_j.contains("rows")) {
        const json& arr = nv_j["rows"];
        const std::string arr_ptr = nv_ptr + "/rows";
        if (arr.is_null()) {
            next.has_rows = false;
            next.rows.clear();
        } else if (!arr.is_array()) {
            addError("V-STRUCT-2", file, arr_ptr,
                     "expected array or null for 'rows', got " + jsonTypeName(arr));
            ok = false;
        } else {
            next.has_rows = true;
            next.rows.clear();
            static const std::vector<std::string> kRowKeys = {
                "expr", "format", "id", "kind", "label", "notes", "visible_if"
            };
            for (size_t i = 0; i < arr.size(); ++i) {
                const json& rj = arr[i];
                const std::string rptr = arr_ptr + "/" + std::to_string(i);
                if (!rj.is_object()) {
                    addError("V-STRUCT-2", file, rptr,
                             "expected object for node_view row, got " + jsonTypeName(rj));
                    ok = false;
                    continue;
                }
                bool row_ok = checkAllowedKeys(rj, file, rptr, kRowKeys);
                if (!rj.contains("kind")) {
                    addError("V-UI-3", file, rptr + "/kind", "node_view row requires 'kind'");
                    ok = false;
                    continue;
                }
                if (!rj["kind"].is_string()) {
                    addError("V-STRUCT-2", file, rptr + "/kind",
                             "expected string for 'kind', got " + jsonTypeName(rj["kind"]));
                    ok = false;
                    continue;
                }

                const std::string kind_str = rj["kind"].get<std::string>();
                NodeViewRow row;
                if (rj.contains("notes") && rj["notes"].is_string()) {
                    row.notes = rj["notes"].get<std::string>();
                }
                if (rj.contains("label")) {
                    if (!rj["label"].is_string()) {
                        addError("V-STRUCT-2", file, rptr + "/label",
                                 "expected string for 'label', got " + jsonTypeName(rj["label"]));
                        row_ok = false;
                    } else {
                        row.label = rj["label"].get<std::string>();
                    }
                }

                bool skip_failed_metric = false;
                if (kind_str == "param") {
                    row.kind = NodeViewRowKind::Param;
                    if (rj.contains("expr")) {
                        addError("V-UI-3", file, rptr + "/expr", "'expr' is only valid on 'text' rows");
                        row_ok = false;
                    }
                    if (rj.contains("format")) {
                        addError("V-UI-3", file, rptr + "/format", "'format' is only valid on 'text' rows");
                        row_ok = false;
                    }
                    if (!rj.contains("id")) {
                        addError("V-UI-3", file, rptr + "/id", "node_view 'param' row requires 'id'");
                        row_ok = false;
                    } else if (!rj["id"].is_string()) {
                        addError("V-STRUCT-2", file, rptr + "/id",
                                 "expected string for 'id', got " + jsonTypeName(rj["id"]));
                        row_ok = false;
                    } else {
                        row.id = rj["id"].get<std::string>();
                        if (!checkProfileParamRef(row.id, rptr + "/id")) {
                            row_ok = false;
                            if (!out_cascade_root.empty()) return false;
                        }
                    }
                } else if (kind_str == "metric") {
                    row.kind = NodeViewRowKind::Metric;
                    if (rj.contains("expr")) {
                        addError("V-UI-3", file, rptr + "/expr", "'expr' is only valid on 'text' rows");
                        row_ok = false;
                    }
                    if (rj.contains("format")) {
                        addError("V-UI-3", file, rptr + "/format", "'format' is only valid on 'text' rows");
                        row_ok = false;
                    }
                    if (!rj.contains("id")) {
                        addError("V-UI-3", file, rptr + "/id", "node_view 'metric' row requires 'id'");
                        row_ok = false;
                    } else if (!rj["id"].is_string()) {
                        addError("V-STRUCT-2", file, rptr + "/id",
                                 "expected string for 'id', got " + jsonTypeName(rj["id"]));
                        row_ok = false;
                    } else {
                        row.id = rj["id"].get<std::string>();
                        if (m_failedMetrics.count(row.id)) {
                            skip_failed_metric = true;
                        } else if (m_pkg.findMetric(row.id) == nullptr) {
                            std::vector<std::string> mcands;
                            for (const auto& m : m_pkg.metrics) mcands.push_back(m.id);
                            std::string msg = "unknown metric '" + row.id + "' in profile '" +
                                              prof.id + "' node_view";
                            if (auto sug = expr::findBestSuggestion(row.id, mcands, &m_suggestionBudget)) {
                                msg += " (did you mean '" + *sug + "'?)";
                            }
                            addError("V-UI-3", file, rptr + "/id", std::move(msg), 0, 0, row.id);
                            row_ok = false;
                        }
                    }
                } else if (kind_str == "setup") {
                    row.kind = NodeViewRowKind::Setup;
                    if (rj.contains("id")) {
                        addError("V-UI-3", file, rptr + "/id", "'id' is not valid on 'setup' rows");
                        row_ok = false;
                    }
                    if (rj.contains("expr")) {
                        addError("V-UI-3", file, rptr + "/expr", "'expr' is only valid on 'text' rows");
                        row_ok = false;
                    }
                    if (rj.contains("format")) {
                        addError("V-UI-3", file, rptr + "/format", "'format' is only valid on 'text' rows");
                        row_ok = false;
                    }
                } else if (kind_str == "text") {
                    row.kind = NodeViewRowKind::Text;
                    if (rj.contains("id")) {
                        addError("V-UI-3", file, rptr + "/id", "'id' is not valid on 'text' rows");
                        row_ok = false;
                    }
                    if (!rj.contains("expr")) {
                        addError("V-UI-3", file, rptr + "/expr", "node_view 'text' row requires 'expr'");
                        row_ok = false;
                    } else if (!rj["expr"].is_string()) {
                        addError("V-STRUCT-2", file, rptr + "/expr",
                                 "expected expression string for 'expr', got " + jsonTypeName(rj["expr"]));
                        row_ok = false;
                    } else {
                        row.expr_src = rj["expr"].get<std::string>();
                        if (!compileNodeViewDisplayExpr(
                                row.expr_src, prof_env, file, rptr + "/expr",
                                row.compiled_expr, out_cascade_root)) {
                            row_ok = false;
                            if (!out_cascade_root.empty()) return false;
                        }
                    }
                    if (rj.contains("format")) {
                        if (!rj["format"].is_string()) {
                            addError("V-STRUCT-2", file, rptr + "/format",
                                     "expected string for 'format', got " + jsonTypeName(rj["format"]));
                            row_ok = false;
                        } else {
                            row.format = rj["format"].get<std::string>();
                        }
                    }
                } else {
                    addError("V-UI-3", file, rptr + "/kind",
                             "invalid node_view row kind '" + kind_str +
                                 "' (expected 'param', 'metric', 'setup', or 'text')",
                             0, 0, kind_str);
                    ok = false;
                    continue;
                }

                if (!compileNodeViewVisibleIf(
                        rj, prof_env, file, rptr + "/visible_if",
                        row.visible_if, out_cascade_root)) {
                    row_ok = false;
                    if (!out_cascade_root.empty()) return false;
                }

                if (skip_failed_metric) {
                    continue;
                }
                if (row_ok) {
                    next.rows.push_back(std::move(row));
                } else {
                    ok = false;
                }
            }
        }
    }

    if (ok) {
        next.is_present = next.has_header_badges || next.has_rows;
        prof.node_view = std::move(next);
    }
    return ok;
}

bool PackageLoader::recompileInheritedNodeView(
    Profile& prof,
    const expr::CompileEnv& prof_env,
    const std::string& file,
    const std::string& nv_ptr,
    std::string& out_cascade_root,
    bool recompile_badges,
    bool recompile_rows) {
    if (!prof.node_view.is_present) {
        return true;
    }
    bool ok = true;
    if (recompile_badges && prof.node_view.has_header_badges) {
        for (size_t i = 0; i < prof.node_view.header_badges.size(); ++i) {
            auto& b = prof.node_view.header_badges[i];
            const std::string bptr = nv_ptr + "/header_badges/" + std::to_string(i);
            if (b.kind == NodeViewBadgeKind::Expr) {
                if (!compileNodeViewDisplayExpr(
                        b.expr_src, prof_env, file, bptr + "/expr",
                        b.compiled_expr, out_cascade_root)) {
                    ok = false;
                    if (!out_cascade_root.empty()) return false;
                }
            }
            if (b.visible_if.is_present && !b.visible_if.is_literal) {
                json fake = {{"visible_if", b.visible_if.expr_src}};
                if (!compileNodeViewVisibleIf(
                        fake, prof_env, file, bptr + "/visible_if",
                        b.visible_if, out_cascade_root)) {
                    ok = false;
                    if (!out_cascade_root.empty()) return false;
                }
            }
        }
    }
    if (recompile_rows && prof.node_view.has_rows) {
        for (size_t i = 0; i < prof.node_view.rows.size(); ++i) {
            auto& r = prof.node_view.rows[i];
            const std::string rptr = nv_ptr + "/rows/" + std::to_string(i);
            if (r.kind == NodeViewRowKind::Text) {
                if (!compileNodeViewDisplayExpr(
                        r.expr_src, prof_env, file, rptr + "/expr",
                        r.compiled_expr, out_cascade_root)) {
                    ok = false;
                    if (!out_cascade_root.empty()) return false;
                }
            }
            if (r.visible_if.is_present && !r.visible_if.is_literal) {
                json fake = {{"visible_if", r.visible_if.expr_src}};
                if (!compileNodeViewVisibleIf(
                        fake, prof_env, file, rptr + "/visible_if",
                        r.visible_if, out_cascade_root)) {
                    ok = false;
                    if (!out_cascade_root.empty()) return false;
                }
            }
        }
    }
    return ok;
}

bool PackageLoader::parseAndCompileVisibilityField(
    const json& parent_obj,
    const char* field,
    expr::ExprContext context,
    const expr::CompileEnv& base_env,
    const std::string& file,
    const std::string& base_ptr,
    BoolOrExpr& in_out_be,
    std::string& out_cascade_root) {
    if (!parent_obj.contains(field)) {
        return true;
    }
    const std::string fptr = base_ptr + "/" + field;
    const json& fj = parent_obj[field];
    BoolOrExpr next;
    if (fj.is_boolean()) {
        next.is_present = true;
        next.is_literal = true;
        next.literal_value = fj.get<bool>();
        next.expr_src = next.literal_value ? "true" : "false";
        in_out_be = std::move(next);
        return true;
    }
    if (!fj.is_string()) {
        addError("V-STRUCT-2", file, fptr,
                 std::string("expected bool or expression string for '") + field +
                     "', got " + jsonTypeName(fj));
        return false;
    }

    next.is_present = true;
    next.is_literal = false;
    next.expr_src = fj.get<std::string>();

    ExpressionCacheKey key{"", context, expr::ExpectedType::Bool, false, next.expr_src};
    expr::CompileResult res;
    auto cache_it = m_exprCache.find(key);
    if (cache_it != m_exprCache.end()) {
        res = cache_it->second;
    } else {
        expr::CompileEnv env = base_env;
        env.context = context;
        env.check_profile_params = false;
        env.profile_params.clear();
        env.let_types.clear();
        env.allow_option = false;
        env.allow_port_in_static = false;
        env.port_has_base_resource = false;
        res = expr::compile(next.expr_src, env, expr::ExpectedType::Bool);
        m_exprCache.emplace(std::move(key), res);
    }

    if (!res.ok) {
        if (auto cause = findSecondaryCompileCause(res.error)) {
            setCause(out_cascade_root, *cause);
            return false;
        }
        addCompileError(res.error, file, fptr);
        return false;
    }
    if (auto cause = findFailedEntityCause(res.expr)) {
        setCause(out_cascade_root, *cause);
        return false;
    }
    recordExprUsage(res.expr);
    next.compiled_expr = std::move(res.expr);
    in_out_be = std::move(next);
    return true;
}

bool PackageLoader::mergeAndCompileProfile(
    Profile& prof,
    const RawEntry& raw,
    const expr::CompileEnv& base_env,
    std::string& out_cascade_root) {
    const json& pj = raw.value;
    bool ok = true;

    // 1. Merge params (append new ones in UI order, deduplicating existing ones, §4.2)
    if (pj.contains("params")) {
        if (!pj["params"].is_array()) {
            addError("V-STRUCT-2", raw.file, raw.json_pointer + "/params",
                     "expected array for 'params', got " + jsonTypeName(pj["params"]));
            return false;
        }
        for (size_t i = 0; i < pj["params"].size(); ++i) {
            const json& pe = pj["params"][i];
            std::string pptr = raw.json_pointer + "/params/" + std::to_string(i);
            if (!pe.is_string()) {
                addError("V-STRUCT-2", raw.file, pptr,
                         "expected parameter id string, got " + jsonTypeName(pe));
                ok = false;
                continue;
            }
            std::string param_id = pe.get<std::string>();
            if (m_pkg.findParameter(param_id) == nullptr) {
                if (m_failedParameters.count(param_id)) {
                    setCause(out_cascade_root, "parameter:" + param_id);
                    ok = false;
                } else {
                    addError("V-EXPR-5", raw.file, pptr,
                             "unknown parameter '" + param_id + "' in profile '" + prof.id + "'",
                             0, 0, param_id);
                    ok = false;
                }
                continue;
            }
            addUnique(prof.params, param_id);
            m_usedParameters.insert(param_id);
        }
    }

    if (!ok || !out_cascade_root.empty()) {
        return false;
    }

    // Verify static parameter expression ordering in prof.params (V-EXPR-5, §5.4)
    for (size_t idx = 0; idx < prof.params.size(); ++idx) {
        const std::string& pid = prof.params[idx];
        const ParameterDef* pdef = m_pkg.findParameter(pid);
        if (pdef == nullptr) continue;

        auto checkParamRefs = [&](const expr::CompiledExpr& cexpr) {
            for (const std::string& ref_p : cexpr.referenced_params) {
                auto it = std::find(prof.params.begin(), prof.params.end(), ref_p);
                if (it == prof.params.end()) {
                    addError("V-EXPR-5", raw.file, raw.json_pointer + "/params",
                             "parameter '" + pid + "' references 'param." + ref_p +
                                 "', which is not listed in profile '" + prof.id + "' params");
                    ok = false;
                } else {
                    size_t ref_idx = static_cast<size_t>(std::distance(prof.params.begin(), it));
                    if (ref_idx >= idx) {
                        addError("V-EXPR-5", raw.file, raw.json_pointer + "/params",
                                 "parameter '" + pid + "' references 'param." + ref_p +
                                     "', which must be listed earlier in profile '" + prof.id + "' params");
                        ok = false;
                    }
                }
            }
        };

        if (pdef->min.compiled_expr.isValid()) checkParamRefs(pdef->min.compiled_expr);
        if (pdef->max.compiled_expr.isValid()) checkParamRefs(pdef->max.compiled_expr);
        if (pdef->count.compiled_expr.isValid()) checkParamRefs(pdef->count.compiled_expr);
        if (pdef->visible_if.compiled_expr.isValid()) checkParamRefs(pdef->visible_if.compiled_expr);
        if (pdef->allowed_if.compiled_expr.isValid()) checkParamRefs(pdef->allowed_if.compiled_expr);
    }

    if (!ok) {
        return false;
    }

    // 2. Merge and compile `let` (§4.1, §4.2, V-ID-1, V-EXPR-1..6)
    if (pj.contains("let")) {
        const json& let_j = pj["let"];
        std::string let_ptr = raw.json_pointer + "/let";
        if (!let_j.is_object()) {
            addError("V-STRUCT-2", raw.file, let_ptr,
                     "expected object for 'let', got " + jsonTypeName(let_j));
            return false;
        }
        for (auto it = let_j.begin(); it != let_j.end(); ++it) {
            const std::string& lname = it.key();
            if (lname == "notes" && it.value().is_string()) continue;
            std::string lptr = let_ptr + "/" + lname;
            if (!expr::isValidIdentifierId(lname) || expr::isReservedIdentifier(lname)) {
                addError("V-ID-1", raw.file, lptr,
                         "invalid let variable name '" + lname +
                             "' (must match [a-z_][a-z0-9_]* and not be a reserved name)");
                ok = false;
                continue;
            }
            if (!it.value().is_string()) {
                addError("V-STRUCT-2", raw.file, lptr,
                         "expected expression string for let '" + lname + "', got " +
                             jsonTypeName(it.value()));
                ok = false;
                continue;
            }
            prof.let[lname] = it.value().get<std::string>();
        }
    }

    if (!ok) {
        return false;
    }

    expr::CompileEnv prof_env = base_env;
    prof_env.profile_id = prof.id;
    prof_env.check_profile_params = true;
    prof_env.profile_params = prof.params;

    expr::LetCompileResult let_res = expr::compileLetMap(prof.let, prof_env);
    if (!let_res.ok) {
        for (const auto& cerr : let_res.errors) {
            if (auto cause = findSecondaryCompileCause(cerr)) {
                setCause(out_cascade_root, *cause);
                return false;
            }
            std::string err_ptr = raw.json_pointer + "/let";
            if (!cerr.offending_symbol.empty() && prof.let.count(cerr.offending_symbol)) {
                err_ptr += "/" + cerr.offending_symbol;
            }
            addCompileError(cerr, raw.file, err_ptr);
        }
        return false;
    }

    for (const auto& [lname, cexpr] : let_res.compiled_lets) {
        if (auto cause = findFailedEntityCause(cexpr)) {
            setCause(out_cascade_root, *cause);
            return false;
        }
        // V-PROF-4: port-bound parameter (uses_port_in_static) cannot be read directly in profile let
        for (const std::string& rp : cexpr.referenced_params) {
            const ParameterDef* pdef = m_pkg.findParameter(rp);
            if (pdef != nullptr && pdef->uses_port_in_static) {
                addError("V-PROF-4", raw.file, raw.json_pointer + "/let/" + lname,
                         "port-bound parameter '" + rp + "' cannot be used outside a recipe port's resource_param",
                         0, 0, rp);
                return false;
            }
        }
        recordExprUsage(cexpr);
    }

    prof.let_evaluation_order = std::move(let_res.evaluation_order);
    prof.compiled_lets = std::move(let_res.compiled_lets);
    prof.let_types = std::move(let_res.let_types);
    prof_env.let_types = prof.let_types;

    auto checkPortBoundParamRefs = [&](const expr::CompiledExpr& cexpr, const std::string& ptr) {
        for (const std::string& rp : cexpr.referenced_params) {
            const ParameterDef* pdef = m_pkg.findParameter(rp);
            if (pdef != nullptr && pdef->uses_port_in_static) {
                addError("V-PROF-4", raw.file, ptr,
                         "port-bound parameter '" + rp + "' cannot be used outside a recipe port's resource_param",
                         0, 0, rp);
                ok = false;
            }
        }
    };

    auto recompileInheritedExpr = [&](const std::string& src,
                                      expr::ExprContext ctx,
                                      expr::ExpectedType expected_t,
                                      const std::string& err_ptr,
                                      bool in_resource_expr,
                                      expr::CompiledExpr& out_compiled) -> bool {
        expr::CompileEnv env = prof_env;
        env.context = ctx;
        env.port_has_base_resource = (ctx == expr::ExprContext::RecipePortFormula);
        expr::CompileResult res = expr::compile(src, env, expected_t);
        if (!res.ok) {
            if (auto cause = findSecondaryCompileCause(res.error)) {
                setCause(out_cascade_root, *cause);
                return false;
            }
            addCompileError(res.error, raw.file, err_ptr);
            ok = false;
            return true;
        }
        if (auto cause = findFailedEntityCause(res.expr)) {
            setCause(out_cascade_root, *cause);
            return false;
        }
        checkPortBoundParamRefs(res.expr, err_ptr);
        recordExprUsage(res.expr, in_resource_expr);
        out_compiled = std::move(res.expr);
        return true;
    };

    // 3. Merge and compile `requires` (appended, §4.2)
    const size_t inherited_requires_count = prof.requires_rules.size();
    if (pj.contains("requires")) {
        const json& req_arr = pj["requires"];
        std::string reqs_ptr = raw.json_pointer + "/requires";
        if (!req_arr.is_array()) {
            addError("V-STRUCT-2", raw.file, reqs_ptr,
                     "expected array for 'requires', got " + jsonTypeName(req_arr));
            ok = false;
        } else {
            static const std::vector<std::string> kRequireKeys = {"expr", "message", "notes"};
            for (size_t i = 0; i < req_arr.size(); ++i) {
                const json& rj = req_arr[i];
                std::string rptr = reqs_ptr + "/" + std::to_string(i);
                if (!rj.is_object()) {
                    addError("V-STRUCT-2", raw.file, rptr,
                             "expected object for requirement, got " + jsonTypeName(rj));
                    ok = false;
                    continue;
                }
                if (!checkAllowedKeys(rj, raw.file, rptr, kRequireKeys)) {
                    ok = false;
                }
                if (!rj.contains("expr") || !rj["expr"].is_string()) {
                    addError("V-STRUCT-2", raw.file, rptr + "/expr",
                             "requirement requires string 'expr'");
                    ok = false;
                    continue;
                }
                if (!rj.contains("message") || !rj["message"].is_string()) {
                    addError("V-STRUCT-2", raw.file, rptr + "/message",
                             "requirement requires string 'message'");
                    ok = false;
                    continue;
                }
                RequireRule rule;
                rule.expr_src = rj["expr"].get<std::string>();
                rule.message = rj["message"].get<std::string>();

                expr::CompileEnv env = prof_env;
                env.context = expr::ExprContext::PreSolveLet;
                expr::CompileResult res = expr::compile(rule.expr_src, env, expr::ExpectedType::Bool);
                if (!res.ok) {
                    if (auto cause = findSecondaryCompileCause(res.error)) {
                        setCause(out_cascade_root, *cause);
                        return false;
                    }
                    addCompileError(res.error, raw.file, rptr + "/expr");
                    ok = false;
                    continue;
                }
                if (auto cause = findFailedEntityCause(res.expr)) {
                    setCause(out_cascade_root, *cause);
                    return false;
                }
                checkPortBoundParamRefs(res.expr, rptr + "/expr");
                recordExprUsage(res.expr);
                rule.compiled_expr = std::move(res.expr);
                prof.requires_rules.push_back(std::move(rule));
            }
        }
    }
    if (!prof.extends.empty()) {
        for (size_t i = 0; i < inherited_requires_count; ++i) {
            if (!recompileInheritedExpr(
                    prof.requires_rules[i].expr_src,
                    expr::ExprContext::PreSolveLet,
                    expr::ExpectedType::Bool,
                    raw.json_pointer + "/requires/" + std::to_string(i) + "/expr",
                    false,
                    prof.requires_rules[i].compiled_expr)) {
                return false;
            }
        }
    }

    // 4. Compile craft_time, input_amount, output_amount, port_enabled, input_enabled, output_enabled
    auto compileReplacedStringFormula = [&](const char* field,
                                            expr::ExprContext ctx,
                                            expr::ExpectedType expected_t,
                                            std::string& in_out_src,
                                            expr::CompiledExpr& out_compiled) {
        std::string fptr = raw.json_pointer + "/" + field;
        if (pj.contains(field)) {
            if (!pj[field].is_string()) {
                addError("V-STRUCT-2", raw.file, fptr,
                         std::string("expected expression string for '") + field +
                             "', got " + jsonTypeName(pj[field]));
                ok = false;
                return;
            }
            in_out_src = pj[field].get<std::string>();
        }
        expr::CompileEnv env = prof_env;
        env.context = ctx;
        env.port_has_base_resource = (ctx == expr::ExprContext::RecipePortFormula);
        expr::CompileResult res = expr::compile(in_out_src, env, expected_t);
        if (!res.ok) {
            if (auto cause = findSecondaryCompileCause(res.error)) {
                setCause(out_cascade_root, *cause);
                ok = false;
                return;
            }
            addCompileError(res.error, raw.file, fptr);
            ok = false;
            return;
        }
        if (auto cause = findFailedEntityCause(res.expr)) {
            setCause(out_cascade_root, *cause);
            ok = false;
            return;
        }
        checkPortBoundParamRefs(res.expr, fptr);
        recordExprUsage(res.expr);
        out_compiled = std::move(res.expr);
    };

    compileReplacedStringFormula(
        "craft_time", expr::ExprContext::PreSolveCraftTime,
        expr::ExpectedType::Number, prof.craft_time_expr, prof.compiled_craft_time);
    compileReplacedStringFormula(
        "input_amount", expr::ExprContext::RecipePortFormula,
        expr::ExpectedType::Number, prof.input_amount_expr, prof.compiled_input_amount);
    compileReplacedStringFormula(
        "output_amount", expr::ExprContext::RecipePortFormula,
        expr::ExpectedType::Number, prof.output_amount_expr, prof.compiled_output_amount);

    auto compileReplacedBoolFormula = [&](const char* field, BoolOrExpr& in_out_be) {
        std::string fptr = raw.json_pointer + "/" + field;
        if (pj.contains(field)) {
            const json& fj = pj[field];
            if (fj.is_boolean()) {
                in_out_be.is_present = true;
                in_out_be.is_literal = true;
                in_out_be.literal_value = fj.get<bool>();
                in_out_be.expr_src = in_out_be.literal_value ? "true" : "false";
            } else if (fj.is_string()) {
                in_out_be.is_present = true;
                in_out_be.is_literal = false;
                in_out_be.expr_src = fj.get<std::string>();
            } else {
                addError("V-STRUCT-2", raw.file, fptr,
                         std::string("expected bool or expression string for '") + field +
                             "', got " + jsonTypeName(fj));
                ok = false;
                return;
            }
        }
        if (in_out_be.is_present && !in_out_be.is_literal) {
            expr::CompileEnv env = prof_env;
            env.context = expr::ExprContext::RecipePortFormula;
            env.port_has_base_resource = true;
            expr::CompileResult res = expr::compile(in_out_be.expr_src, env, expr::ExpectedType::Bool);
            if (!res.ok) {
                if (auto cause = findSecondaryCompileCause(res.error)) {
                    setCause(out_cascade_root, *cause);
                    ok = false;
                    return;
                }
                addCompileError(res.error, raw.file, fptr);
                ok = false;
                return;
            }
            if (auto cause = findFailedEntityCause(res.expr)) {
                setCause(out_cascade_root, *cause);
                ok = false;
                return;
            }
            checkPortBoundParamRefs(res.expr, fptr);
            recordExprUsage(res.expr);
            in_out_be.compiled_expr = std::move(res.expr);
        }
    };

    compileReplacedBoolFormula("port_enabled", prof.port_enabled);
    compileReplacedBoolFormula("input_enabled", prof.input_enabled);
    compileReplacedBoolFormula("output_enabled", prof.output_enabled);

    if (!parseAndCompileVisibilityField(
            pj, "visible_if", expr::ExprContext::MachineVisibility,
            base_env, raw.file, raw.json_pointer, prof.visible_if, out_cascade_root)) {
        ok = false;
    }
    if (!parseAndCompileVisibilityField(
            pj, "recipe_visible_if", expr::ExprContext::RecipeVisibility,
            base_env, raw.file, raw.json_pointer, prof.recipe_visible_if, out_cascade_root)) {
        ok = false;
    }

    // 5. Merge and compile extra_ports (§4.2, §4.3, V-PROF-4, V-REF-1)
    std::unordered_set<std::string> overridden_extra_port_ids;
    if (pj.contains("extra_ports")) {
        const json& ep_arr = pj["extra_ports"];
        std::string eps_ptr = raw.json_pointer + "/extra_ports";
        if (!ep_arr.is_array()) {
            addError("V-STRUCT-2", raw.file, eps_ptr,
                     "expected array for 'extra_ports', got " + jsonTypeName(ep_arr));
            ok = false;
        } else {
            static const std::vector<std::string> kExtraPortKeys = {
                "amount", "dir", "enabled", "id", "notes", "resource",
                "resource_expr", "resource_param"
            };
            for (size_t i = 0; i < ep_arr.size(); ++i) {
                const json& epj = ep_arr[i];
                std::string ep_ptr = eps_ptr + "/" + std::to_string(i);
                if (!epj.is_object()) {
                    addError("V-STRUCT-2", raw.file, ep_ptr,
                             "expected object for extra_port, got " + jsonTypeName(epj));
                    ok = false;
                    continue;
                }
                if (!checkAllowedKeys(epj, raw.file, ep_ptr, kExtraPortKeys)) {
                    ok = false;
                }

                ExtraPortDef ep;
                if (!epj.contains("id") || !epj["id"].is_string()) {
                    addError("V-ID-1", raw.file, ep_ptr + "/id", "missing required extra_port 'id'");
                    ok = false;
                    continue;
                }
                ep.id = epj["id"].get<std::string>();
                if (!expr::isValidSlugId(ep.id)) {
                    addError("V-ID-1", raw.file, ep_ptr + "/id",
                             "invalid extra_port id '" + ep.id + "' (must match [a-z0-9_-]+)");
                    ok = false;
                }
                if (!overridden_extra_port_ids.insert(ep.id).second) {
                    addError("V-PROF-4", raw.file, ep_ptr + "/id",
                             "duplicate extra_port id '" + ep.id + "' in profile '" + prof.id + "'");
                    ok = false;
                }

                if (!epj.contains("dir") || !epj["dir"].is_string()) {
                    addError("V-PROF-4", raw.file, ep_ptr + "/dir",
                             "extra_port requires 'dir' ('in' or 'out')");
                    ok = false;
                } else {
                    ep.dir = epj["dir"].get<std::string>();
                    if (ep.dir != "in" && ep.dir != "out") {
                        addError("V-PROF-4", raw.file, ep_ptr + "/dir",
                                 "extra_port 'dir' must be 'in' or 'out', got '" + ep.dir + "'");
                        ok = false;
                    }
                }
                ep.slot_key = (ep.dir == "out" ? "xout:" : "xin:") + ep.id;

                int res_spec_count = 0;
                if (epj.contains("resource")) ++res_spec_count;
                if (epj.contains("resource_param")) ++res_spec_count;
                if (epj.contains("resource_expr")) ++res_spec_count;
                if (res_spec_count != 1) {
                    addError("V-PROF-4", raw.file, ep_ptr,
                             "extra_port must specify exactly one of 'resource', 'resource_param', or 'resource_expr'");
                    ok = false;
                } else if (epj.contains("resource")) {
                    if (!epj["resource"].is_string()) {
                        addError("V-STRUCT-2", raw.file, ep_ptr + "/resource",
                                 "expected string for 'resource', got " + jsonTypeName(epj["resource"]));
                        ok = false;
                    } else {
                        std::string rid = epj["resource"].get<std::string>();
                        if (m_pkg.findResource(rid) == nullptr) {
                            if (m_failedResources.count(rid)) {
                                setCause(out_cascade_root, "resource:" + rid);
                                return false;
                            }
                            addError("V-REF-1", raw.file, ep_ptr + "/resource",
                                     "unknown resource '" + rid + "'", 0, 0, rid);
                            ok = false;
                        } else {
                            ep.resource = rid;
                            m_usedResources.insert(rid);
                        }
                    }
                } else if (epj.contains("resource_param")) {
                    if (!epj["resource_param"].is_string()) {
                        addError("V-STRUCT-2", raw.file, ep_ptr + "/resource_param",
                                 "expected string for 'resource_param', got " +
                                     jsonTypeName(epj["resource_param"]));
                        ok = false;
                    } else {
                        std::string rparam = epj["resource_param"].get<std::string>();
                        const ParameterDef* pdef = m_pkg.findParameter(rparam);
                        bool in_prof = std::find(prof.params.begin(), prof.params.end(), rparam) !=
                                       prof.params.end();
                        if (pdef == nullptr) {
                            if (m_failedParameters.count(rparam)) {
                                setCause(out_cascade_root, "parameter:" + rparam);
                                return false;
                            }
                            addError("V-PROF-4", raw.file, ep_ptr + "/resource_param",
                                     "'" + rparam + "' is not a parameter of profile '" + prof.id + "'",
                                     0, 0, rparam);
                            ok = false;
                        } else if (!in_prof || pdef->type != ParameterType::ResourceChoice) {
                            addError("V-PROF-4", raw.file, ep_ptr + "/resource_param",
                                     "'" + rparam + "' is not a resource_choice parameter of profile '" +
                                         prof.id + "'", 0, 0, rparam);
                            ok = false;
                        } else if (pdef->uses_port_in_static) {
                            addError("V-PROF-4", raw.file, ep_ptr + "/resource_param",
                                     "port-bound parameter '" + rparam +
                                         "' cannot be used on an extra_port", 0, 0, rparam);
                            ok = false;
                        } else {
                            ep.resource_param = rparam;
                            m_usedParameters.insert(rparam);
                        }
                    }
                } else if (epj.contains("resource_expr")) {
                    if (!epj["resource_expr"].is_string()) {
                        addError("V-STRUCT-2", raw.file, ep_ptr + "/resource_expr",
                                 "expected expression string for 'resource_expr', got " +
                                     jsonTypeName(epj["resource_expr"]));
                        ok = false;
                    } else {
                        ep.resource_expr = epj["resource_expr"].get<std::string>();
                        expr::CompileEnv env = prof_env;
                        env.context = expr::ExprContext::PreSolveAfterCraftTime;
                        expr::CompileResult res = expr::compile(
                            *ep.resource_expr, env, expr::ExpectedType::ResourceOrString);
                        if (!res.ok) {
                            if (auto cause = findSecondaryCompileCause(res.error)) {
                                setCause(out_cascade_root, *cause);
                                return false;
                            }
                            addCompileError(res.error, raw.file, ep_ptr + "/resource_expr");
                            ok = false;
                        } else if (auto cause = findFailedEntityCause(res.expr)) {
                            setCause(out_cascade_root, *cause);
                            return false;
                        } else {
                            checkPortBoundParamRefs(res.expr, ep_ptr + "/resource_expr");
                            recordExprUsage(res.expr, true);
                            ep.compiled_resource_expr = std::move(res.expr);
                        }
                    }
                }

                if (!epj.contains("amount")) {
                    addError("V-STRUCT-2", raw.file, ep_ptr + "/amount",
                             "extra_port requires 'amount' expression");
                    ok = false;
                } else if (epj["amount"].is_number()) {
                    double d = epj["amount"].get<double>();
                    if (!std::isfinite(d)) {
                        addError("V-NUM-1", raw.file, ep_ptr + "/amount", "extra_port amount must be finite");
                        ok = false;
                    } else {
                        ep.amount_expr = formatDoubleLiteral(d);
                    }
                } else if (epj["amount"].is_string()) {
                    ep.amount_expr = epj["amount"].get<std::string>();
                } else {
                    addError("V-STRUCT-2", raw.file, ep_ptr + "/amount",
                             "expected expression string for 'amount', got " +
                                 jsonTypeName(epj["amount"]));
                    ok = false;
                }

                if (!ep.amount_expr.empty()) {
                    expr::CompileEnv env = prof_env;
                    env.context = expr::ExprContext::PreSolveAfterCraftTime;
                    expr::CompileResult res = expr::compile(
                        ep.amount_expr, env, expr::ExpectedType::Number);
                    if (!res.ok) {
                        if (auto cause = findSecondaryCompileCause(res.error)) {
                            setCause(out_cascade_root, *cause);
                            return false;
                        }
                        addCompileError(res.error, raw.file, ep_ptr + "/amount");
                        ok = false;
                    } else if (auto cause = findFailedEntityCause(res.expr)) {
                        setCause(out_cascade_root, *cause);
                        return false;
                    } else {
                        checkPortBoundParamRefs(res.expr, ep_ptr + "/amount");
                        recordExprUsage(res.expr);
                        ep.compiled_amount = std::move(res.expr);
                    }
                }

                ep.enabled.is_present = true;
                ep.enabled.is_literal = true;
                ep.enabled.literal_value = true;
                if (epj.contains("enabled")) {
                    const json& en_j = epj["enabled"];
                    if (en_j.is_boolean()) {
                        ep.enabled.is_literal = true;
                        ep.enabled.literal_value = en_j.get<bool>();
                    } else if (en_j.is_string()) {
                        ep.enabled.is_literal = false;
                        ep.enabled.expr_src = en_j.get<std::string>();
                        expr::CompileEnv env = prof_env;
                        env.context = expr::ExprContext::PreSolveAfterCraftTime;
                        expr::CompileResult res = expr::compile(
                            ep.enabled.expr_src, env, expr::ExpectedType::Bool);
                        if (!res.ok) {
                            if (auto cause = findSecondaryCompileCause(res.error)) {
                                setCause(out_cascade_root, *cause);
                                return false;
                            }
                            addCompileError(res.error, raw.file, ep_ptr + "/enabled");
                            ok = false;
                        } else if (auto cause = findFailedEntityCause(res.expr)) {
                            setCause(out_cascade_root, *cause);
                            return false;
                        } else {
                            checkPortBoundParamRefs(res.expr, ep_ptr + "/enabled");
                            recordExprUsage(res.expr);
                            ep.enabled.compiled_expr = std::move(res.expr);
                        }
                    } else {
                        addError("V-STRUCT-2", raw.file, ep_ptr + "/enabled",
                                 "expected bool or expression string for 'enabled', got " +
                                     jsonTypeName(en_j));
                        ok = false;
                    }
                }

                // Merge into prof.extra_ports: replace at parent's position if id exists, else append (§4.2)
                auto existing_it = std::find_if(
                    prof.extra_ports.begin(), prof.extra_ports.end(),
                    [&](const ExtraPortDef& existing) { return existing.id == ep.id; });
                if (existing_it != prof.extra_ports.end()) {
                    *existing_it = std::move(ep);
                } else {
                    prof.extra_ports.push_back(std::move(ep));
                }
            }
        }
    }
    if (!prof.extends.empty()) {
        for (ExtraPortDef& ep : prof.extra_ports) {
            if (overridden_extra_port_ids.count(ep.id)) {
                continue;
            }
            const std::string ep_ptr = raw.json_pointer + "/extra_ports/" + ep.id;
            if (ep.resource_param.has_value()) {
                const ParameterDef* pdef = m_pkg.findParameter(*ep.resource_param);
                if (pdef != nullptr && pdef->uses_port_in_static) {
                    addError("V-PROF-4", raw.file, ep_ptr + "/resource_param",
                             "port-bound parameter '" + *ep.resource_param +
                                 "' cannot be used on an extra_port");
                    ok = false;
                }
            }
            if (ep.resource_expr.has_value()) {
                if (!recompileInheritedExpr(
                        *ep.resource_expr,
                        expr::ExprContext::PreSolveAfterCraftTime,
                        expr::ExpectedType::ResourceOrString,
                        ep_ptr + "/resource_expr",
                        true,
                        ep.compiled_resource_expr)) {
                    return false;
                }
            }
            if (!ep.amount_expr.empty()) {
                if (!recompileInheritedExpr(
                        ep.amount_expr,
                        expr::ExprContext::PreSolveAfterCraftTime,
                        expr::ExpectedType::Number,
                        ep_ptr + "/amount",
                        false,
                        ep.compiled_amount)) {
                    return false;
                }
            }
            if (ep.enabled.is_present && !ep.enabled.is_literal) {
                if (!recompileInheritedExpr(
                        ep.enabled.expr_src,
                        expr::ExprContext::PreSolveAfterCraftTime,
                        expr::ExpectedType::Bool,
                        ep_ptr + "/enabled",
                        false,
                        ep.enabled.compiled_expr)) {
                    return false;
                }
            }
        }
    }

    // 6. Merge and compile metrics (§4.2, §6.2, V-PROF-3)
    std::unordered_set<std::string> overridden_metric_ids;
    if (pj.contains("metrics")) {
        const json& met_j = pj["metrics"];
        std::string mets_ptr = raw.json_pointer + "/metrics";
        if (!met_j.is_object()) {
            addError("V-STRUCT-2", raw.file, mets_ptr,
                     "expected object for 'metrics', got " + jsonTypeName(met_j));
            ok = false;
        } else {
            for (auto it = met_j.begin(); it != met_j.end(); ++it) {
                const std::string& mid = it.key();
                if (mid == "notes" && it.value().is_string()) continue;
                overridden_metric_ids.insert(mid);
                std::string mptr = mets_ptr + "/" + mid;

                // §9.1: When a Metric failed validation (V-MET-1), remove only that metric entry
                // from profile.metrics without dropping the profile!
                if (m_failedMetrics.count(mid)) {
                    prof.metrics.erase(mid);
                    prof.metric_order.erase(
                        std::remove(prof.metric_order.begin(), prof.metric_order.end(), mid),
                        prof.metric_order.end());
                    continue;
                }

                if (m_pkg.findMetric(mid) == nullptr) {
                    addError("V-PROF-3", raw.file, mptr,
                             "unknown metric '" + mid + "' in profile '" + prof.id + "'", 0, 0, mid);
                    ok = false;
                    continue;
                }

                m_usedMetrics.insert(mid);
                ProfileMetricEntry mentry;
                if (!compileProfileMetricEntry(
                        mid, it.value(), raw.file, mptr, prof_env, mentry, out_cascade_root)) {
                    if (!out_cascade_root.empty()) return false;
                    ok = false;
                    continue;
                }
                checkPortBoundParamRefs(mentry.compiled_expr, mptr);
                if (mentry.enabled.compiled_expr.isValid()) {
                    checkPortBoundParamRefs(mentry.enabled.compiled_expr, mptr + "/enabled");
                }
                addUnique(prof.metric_order, mid);
                prof.metrics[mid] = std::move(mentry);
            }
        }
    }
    if (!prof.extends.empty()) {
        for (const std::string& mid : prof.metric_order) {
            if (overridden_metric_ids.count(mid)) {
                continue;
            }
            auto mit = prof.metrics.find(mid);
            if (mit == prof.metrics.end()) {
                continue;
            }
            ProfileMetricEntry& mentry = mit->second;
            const std::string mptr = raw.json_pointer + "/metrics/" + mid;
            if (mentry.enabled.is_present && !mentry.enabled.is_literal) {
                if (!recompileInheritedExpr(
                        mentry.enabled.expr_src,
                        expr::ExprContext::PreSolveAfterCraftTime,
                        expr::ExpectedType::Bool,
                        mptr + "/enabled",
                        false,
                        mentry.enabled.compiled_expr)) {
                    return false;
                }
            }
            const expr::ExprContext form_ctx =
                (mentry.form == MetricFormKind::Value)
                    ? expr::ExprContext::PostSolveMetricValue
                    : expr::ExprContext::PreSolveAfterCraftTime;
            if (!recompileInheritedExpr(
                    mentry.expr_src,
                    form_ctx,
                    expr::ExpectedType::Number,
                    mptr,
                    false,
                    mentry.compiled_expr)) {
                return false;
            }
        }
    }

    if (pj.contains("complexity_weight")) {
        const json& cw = pj["complexity_weight"];
        const std::string cw_ptr = raw.json_pointer + "/complexity_weight";
        if (!cw.is_number()) {
            addError("V-STRUCT-2", raw.file, cw_ptr,
                     "expected number for 'complexity_weight', got " + jsonTypeName(cw));
            ok = false;
        } else {
            double w = cw.get<double>();
            if (!std::isfinite(w) || w <= 0.0) {
                addError("V-NUM-1", raw.file, cw_ptr,
                         "profile complexity_weight must be > 0, got " + std::to_string(w));
                ok = false;
            } else {
                prof.complexity_weight = w;
            }
        }
    }

    // 7. UI extensions on Profile: icon_param, icon_badge (V-UI-1) & node_view (V-UI-3)
    if (!parseAndValidateIconParamAndBadge(
            pj, &prof.params, prof.id, &prof_env, raw.file, raw.json_pointer,
            prof.icon_param, nullptr, prof.icon_badges, nullptr, out_cascade_root)) {
        if (!out_cascade_root.empty()) return false;
        ok = false;
    } else if (!pj.contains("icon_badge") && !prof.extends.empty() && !prof.icon_badges.empty()) {
        if (!recompileInheritedIconBadges(prof, prof_env, raw.file, raw.json_pointer, out_cascade_root)) {
            if (!out_cascade_root.empty()) return false;
            ok = false;
        }
    }

    if (pj.contains("node_view")) {
        const json& nv_j = pj["node_view"];
        if (!parseAndCompileNodeView(
                prof, nv_j, prof_env, raw.file, raw.json_pointer + "/node_view",
                out_cascade_root)) {
            if (!out_cascade_root.empty()) return false;
            ok = false;
        } else if (!prof.extends.empty() && nv_j.is_object()) {
            const bool recompileBadges = !nv_j.contains("header_badges") && prof.node_view.has_header_badges;
            const bool recompileRows = !nv_j.contains("rows") && prof.node_view.has_rows;
            if (recompileBadges || recompileRows) {
                if (!recompileInheritedNodeView(
                        prof, prof_env, raw.file, raw.json_pointer + "/node_view",
                        out_cascade_root, recompileBadges, recompileRows)) {
                    if (!out_cascade_root.empty()) return false;
                    ok = false;
                }
            }
        }
    } else if (!prof.extends.empty() && prof.node_view.is_present) {
        if (!recompileInheritedNodeView(
                prof, prof_env, raw.file, raw.json_pointer + "/node_view",
                out_cascade_root)) {
            if (!out_cascade_root.empty()) return false;
            ok = false;
        }
    }

    return ok && out_cascade_root.empty();
}


} // namespace gamedata::loader_detail
