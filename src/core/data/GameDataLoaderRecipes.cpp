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
// Stage 7: Machines (§2.7)
// ========================================================================

void PackageLoader::runStage7() {
    static const std::vector<std::string> kMachineKeys = {
        "attrs", "categories", "complexity_weight", "icon_badge", "icon_param",
        "id", "name", "notes", "profile", "speed", "visible_if"
    };
    expr::CompileEnv base_env = buildBaseCompileEnv();
    std::unordered_map<std::string, std::pair<std::string, std::string>> first_seen_mach;

    for (const RawArrayItem& item : m_rawMachines) {
        if (!item.value.is_object()) {
            addError("V-STRUCT-2", item.file, item.json_pointer,
                     "expected object for machine, got " + jsonTypeName(item.value));
            continue;
        }
        const json& mj = item.value;
        const size_t errors_before = m_report.errors.size();
        EntityScope entity_scope(
            m_currentEntity,
            (mj.contains("id") && mj["id"].is_string() && !mj["id"].get<std::string>().empty())
                ? ("machine:" + mj["id"].get<std::string>())
                : std::string{});
        bool ok = checkAllowedKeys(mj, item.file, item.json_pointer, kMachineKeys);
        std::string cascade_root;

        std::string id;
        if (!mj.contains("id")) {
            addError("V-ID-1", item.file, item.json_pointer + "/id", "missing required machine 'id'");
            ok = false;
        } else if (!mj["id"].is_string()) {
            addError("V-STRUCT-2", item.file, item.json_pointer + "/id",
                     "expected string for machine 'id', got " + jsonTypeName(mj["id"]));
            ok = false;
        } else {
            id = mj["id"].get<std::string>();
            if (!expr::isValidSlugId(id)) {
                addError("V-ID-1", item.file, item.json_pointer + "/id",
                         "invalid machine id '" + id + "' (must match [a-z0-9_-]+)", 0, 0, id);
                ok = false;
            }
        }

        if (!id.empty()) {
            auto seen_it = first_seen_mach.find(id);
            if (seen_it != first_seen_mach.end()) {
                addError("V-ID-2", item.file, item.json_pointer + "/id",
                         "duplicate machine id '" + id + "' (first defined at " +
                             seen_it->second.first + ": " + seen_it->second.second + ")",
                         0, 0, id);
                markDropped("machines", id);
                continue;
            }
            first_seen_mach[id] = {item.file, item.json_pointer};
        }

        Machine mach;
        mach.id = id;
        mach.name = id;

        if (mj.contains("name")) {
            if (!mj["name"].is_string()) {
                addError("V-STRUCT-2", item.file, item.json_pointer + "/name",
                         "expected string for 'name', got " + jsonTypeName(mj["name"]));
                ok = false;
            } else {
                mach.name = mj["name"].get<std::string>();
            }
        }

        if (mj.contains("profile")) {
            if (!mj["profile"].is_string()) {
                addError("V-STRUCT-2", item.file, item.json_pointer + "/profile",
                         "expected string for 'profile', got " + jsonTypeName(mj["profile"]));
                ok = false;
            } else {
                mach.profile = mj["profile"].get<std::string>();
            }
        }

        if (m_pkg.findProfile(mach.profile) == nullptr) {
            if (m_failedProfiles.count(mach.profile)) {
                setCause(cascade_root, "profile:" + mach.profile);
                ok = false;
            } else {
                std::vector<std::string> prof_cands;
                for (const auto& p : m_pkg.profiles) prof_cands.push_back(p.id);
                std::string msg = "unknown profile '" + mach.profile + "'";
                auto sug = expr::findBestSuggestion(mach.profile, prof_cands, &m_suggestionBudget);
                if (sug.has_value()) msg += " (did you mean '" + *sug + "'?)";
                addError("V-REF-4", item.file, item.json_pointer + "/profile", std::move(msg),
                         0, 0, mach.profile);
                ok = false;
            }
        }

        if (mj.contains("categories")) {
            if (!mj["categories"].is_array()) {
                addError("V-STRUCT-2", item.file, item.json_pointer + "/categories",
                         "expected array for 'categories', got " + jsonTypeName(mj["categories"]));
                ok = false;
            } else {
                for (size_t ci = 0; ci < mj["categories"].size(); ++ci) {
                    const json& ce = mj["categories"][ci];
                    std::string cptr = item.json_pointer + "/categories/" + std::to_string(ci);
                    if (!ce.is_string()) {
                        addError("V-STRUCT-2", item.file, cptr,
                                 "expected string category, got " + jsonTypeName(ce));
                        ok = false;
                    } else {
                        std::string cat = ce.get<std::string>();
                        if (!expr::isValidSlugId(cat)) {
                            addError("V-ID-1", item.file, cptr,
                                     "invalid category '" + cat + "' (must match [a-z0-9_-]+)",
                                     0, 0, cat);
                            ok = false;
                        } else {
                            addUnique(mach.categories, cat);
                        }
                    }
                }
            }
        }

        if (mj.contains("speed")) {
            if (!mj["speed"].is_number()) {
                addError("V-STRUCT-2", item.file, item.json_pointer + "/speed",
                         "expected number, got " + jsonTypeName(mj["speed"]));
                ok = false;
            } else {
                double sp = mj["speed"].get<double>();
                if (!std::isfinite(sp) || sp <= 0.0) {
                    addError("V-NUM-1", item.file, item.json_pointer + "/speed",
                             "machine speed must be > 0, got " + std::to_string(sp));
                    ok = false;
                } else {
                    mach.speed = sp;
                }
            }
        }

        if (mj.contains("complexity_weight")) {
            if (!mj["complexity_weight"].is_number()) {
                addError("V-STRUCT-2", item.file, item.json_pointer + "/complexity_weight",
                         "expected number, got " + jsonTypeName(mj["complexity_weight"]));
                ok = false;
            } else {
                double cw = mj["complexity_weight"].get<double>();
                if (!std::isfinite(cw) || cw <= 0.0) {
                    addError("V-NUM-1", item.file, item.json_pointer + "/complexity_weight",
                             "machine complexity_weight must be > 0, got " + std::to_string(cw));
                    ok = false;
                } else {
                    mach.complexity_weight = cw;
                }
            }
        }

        if (mj.contains("attrs")) {
            if (!validateEntityAttrs(
                    "machine", "/attributes/machine",
                    m_pkg.attributes["machine"], m_failedAttrs["machine"],
                    mj["attrs"], item.file, item.json_pointer + "/attrs",
                    mach.attrs, cascade_root)) {
                ok = false;
            }
        }

        if (!parseAndCompileVisibilityField(
                mj, "visible_if", expr::ExprContext::MachineVisibility,
                base_env, item.file, item.json_pointer, mach.visible_if, cascade_root)) {
            ok = false;
        }

        const Profile* resolved_prof = m_pkg.findProfile(mach.profile);
        expr::CompileEnv mach_badge_env;
        const expr::CompileEnv* mach_badge_env_ptr = nullptr;
        if (resolved_prof != nullptr && mj.contains("icon_badge")) {
            mach_badge_env = base_env;
            mach_badge_env.check_profile_params = true;
            mach_badge_env.profile_params = resolved_prof->params;
            mach_badge_env.let_types = resolved_prof->let_types;
            mach_badge_env_ptr = &mach_badge_env;
        }
        if (!parseAndValidateIconParamAndBadge(
                mj,
                resolved_prof != nullptr ? &resolved_prof->params : nullptr,
                mach.profile,
                mach_badge_env_ptr,
                item.file,
                item.json_pointer,
                mach.icon_param,
                &mach.icon_param_overridden,
                mach.icon_badges,
                &mach.icon_badge_overridden,
                cascade_root)) {
            ok = false;
        }

        if (ok && cascade_root.empty() && !mach.id.empty()) {
            if (mach.visible_if.is_present) {
                m_pkg.has_entity_visibility = true;
            }
            for (const std::string& cat : mach.categories) {
                addUnique(m_pkg.category_to_machines[cat], mach.id);
                addUnique(m_pkg.category_to_profiles[cat], mach.profile);
            }
            m_pkg.machine_index[mach.id] = m_pkg.machines.size();
            m_pkg.machines.push_back(std::move(mach));
        } else {
            const bool is_pure_cascade = !cascade_root.empty() && m_report.errors.size() == errors_before;
            if (is_pure_cascade && !id.empty()) {
                recordCascadeDrop("machine", id, cascade_root);
            }
            const std::string eff_root = is_pure_cascade
                ? resolveDropRoot(cascade_root)
                : (id.empty() ? std::string{} : ("machine:" + id));
            for (const std::string& cat : mach.categories) {
                m_categoriesOfFailedMachines.insert(cat);
                if (!eff_root.empty()) {
                    m_failedCategoryCause.emplace(cat, eff_root);
                }
            }
            if (!id.empty()) {
                m_failedMachines.insert(id);
                markDropped("machines", id);
            }
        }
    }
}

// ========================================================================
// Stage 8: Recipes (§2.8, §4.4)
// ========================================================================

expr::CompileResult PackageLoader::compileCachedWithProfile(
    const Profile& prof,
    const expr::CompileEnv& base_env,
    expr::ExprContext context,
    expr::ExpectedType expected_type,
    bool port_has_base_resource,
    const std::string& source,
    bool allow_cache) {
    ExpressionCacheKey key{prof.id, context, expected_type, port_has_base_resource, source};
    if (allow_cache) {
        auto it = m_exprCache.find(key);
        if (it != m_exprCache.end()) {
            return it->second;
        }
    }

    expr::CompileEnv env = base_env;
    env.context = context;
    env.profile_id = prof.id;
    env.check_profile_params = true;
    env.profile_params = prof.params;
    env.let_types = prof.let_types;
    env.port_has_base_resource = port_has_base_resource;

    expr::CompileResult res = expr::compile(source, env, expected_type);
    if (allow_cache) {
        m_exprCache.emplace(std::move(key), res);
    }
    return res;
}

bool PackageLoader::parseRecipePortList(
    const json& ports_j,
    const std::string& recipe_id,
    const std::string& dir,
    const std::string& file,
    const std::string& base_ptr,
    std::vector<RecipePort>& out_ports,
    std::unordered_set<std::string>& seen_resource_params_on_recipe,
    double& out_items_total,
    double& out_fluids_total,
    bool& out_needs_profile_compile,
    std::string& out_cascade_root) {
    if (!ports_j.is_array()) {
        addError("V-STRUCT-2", file, base_ptr,
                 "expected array for '" + dir + "', got " + jsonTypeName(ports_j));
        return false;
    }

    static const std::vector<std::string> kLongPortKeys = {
        "amount", "amount_expr", "attrs", "catalyst", "chance",
        "enabled", "notes", "res", "resource_expr", "resource_param"
    };

    bool ok = true;
    std::vector<std::string> res_candidates;
    auto ensureResCandidates = [&]() -> const std::vector<std::string>& {
        if (res_candidates.empty() && !m_pkg.resources.empty()) {
            res_candidates.reserve(m_pkg.resources.size());
            for (const auto& r : m_pkg.resources) res_candidates.push_back(r.id);
            std::sort(res_candidates.begin(), res_candidates.end());
        }
        return res_candidates;
    };

    out_ports.reserve(out_ports.size() + ports_j.size());

    for (size_t i = 0; i < ports_j.size(); ++i) {
        const json& pj = ports_j[i];
        auto makePptr = [&]() { return base_ptr + "/" + std::to_string(i); };
        RecipePort port;
        port.dir = dir;
        port.index = i;
        port.slot_key = dir + ":" + std::to_string(i);
        size_t resolved_res_idx = static_cast<size_t>(-1);

        if (pj.is_array()) {
            // Short tuple form: [resource, amount] or [resource, amount, chance]
            if (pj.size() != 2 && pj.size() != 3) {
                addError("V-STRUCT-2", file, makePptr(),
                         "port tuple must have 2 or 3 elements [resource, amount[, chance]]");
                ok = false;
                continue;
            }
            if (!pj[0].is_string()) {
                addError("V-STRUCT-2", file, makePptr() + "/0",
                         "expected resource id string, got " + jsonTypeName(pj[0]));
                ok = false;
                continue;
            }
            const std::string& rid = pj[0].get_ref<const std::string&>();
            auto rit = m_pkg.resource_index.find(rid);
            if (rit == m_pkg.resource_index.end()) {
                if (m_failedResources.count(rid)) {
                    setCause(out_cascade_root, "resource:" + rid);
                    ok = false;
                    continue;
                }
                std::string msg = "unknown resource '" + rid + "'";
                auto sug = expr::findBestSuggestion(rid, ensureResCandidates(), &m_suggestionBudget);
                if (sug.has_value()) msg += " (did you mean '" + *sug + "'?)";
                addError("V-REF-1", file, makePptr(), std::move(msg), 0, 0, rid);
                ok = false;
            } else {
                port.res = rid;
                resolved_res_idx = rit->second;
                if (resolved_res_idx < m_resourceUsedFlags.size()) {
                    m_resourceUsedFlags[resolved_res_idx] = 1;
                } else {
                    m_usedResources.insert(rid);
                }
            }

            if (!pj[1].is_number()) {
                addError("V-STRUCT-2", file, makePptr() + "/1",
                         "expected number for port amount, got " + jsonTypeName(pj[1]));
                ok = false;
            } else {
                double amt = pj[1].get<double>();
                if (!std::isfinite(amt) || amt <= 0.0) {
                    addError("V-NUM-2", file, makePptr(),
                             "amount must be > 0 (use 'setup' for items that are not consumed)");
                    ok = false;
                } else {
                    port.amount = amt;
                }
            }

            if (pj.size() == 3) {
                if (!pj[2].is_number()) {
                    addError("V-STRUCT-2", file, makePptr() + "/2",
                             "expected number for port chance, got " + jsonTypeName(pj[2]));
                    ok = false;
                } else {
                    double ch = pj[2].get<double>();
                    if (!std::isfinite(ch) || ch <= 0.0 || ch > 1.0) {
                        addError("V-NUM-3", file, makePptr(),
                                 "chance " + std::to_string(ch) + " outside (0, 1]");
                        ok = false;
                    } else {
                        port.chance = ch;
                    }
                }
            }
        } else if (pj.is_object()) {
            // Long form
            const std::string pptr = makePptr();
            if (!checkAllowedKeys(pj, file, pptr, kLongPortKeys)) {
                ok = false;
            }

            const bool has_res = pj.contains("res");
            const bool has_rparam = pj.contains("resource_param");
            const bool has_rexpr = pj.contains("resource_expr");

            if (!has_res && !has_rparam && !has_rexpr) {
                addError("V-PROF-4", file, pptr,
                         "recipe port must specify at least one of 'res', 'resource_param', or 'resource_expr'");
                ok = false;
            }
            if (has_rparam && has_rexpr) {
                addError("V-PROF-4", file, pptr,
                         "'resource_param' and 'resource_expr' are mutually exclusive on a port");
                ok = false;
            }

            if (has_res) {
                if (!pj["res"].is_string()) {
                    addError("V-STRUCT-2", file, pptr + "/res",
                             "expected string for 'res', got " + jsonTypeName(pj["res"]));
                    ok = false;
                } else {
                    std::string rid = pj["res"].get<std::string>();
                    if (m_pkg.findResource(rid) == nullptr) {
                        if (m_failedResources.count(rid)) {
                            setCause(out_cascade_root, "resource:" + rid);
                            ok = false;
                        } else {
                            std::string msg = "unknown resource '" + rid + "'";
                            auto sug = expr::findBestSuggestion(
                                rid, ensureResCandidates(), &m_suggestionBudget);
                            if (sug.has_value()) msg += " (did you mean '" + *sug + "'?)";
                            addError("V-REF-1", file, pptr + "/res", std::move(msg), 0, 0, rid);
                            ok = false;
                        }
                    } else {
                        port.res = rid;
                        m_usedResources.insert(rid);
                    }
                }
            }

            if (has_rparam) {
                if (!pj["resource_param"].is_string()) {
                    addError("V-STRUCT-2", file, pptr + "/resource_param",
                             "expected string for 'resource_param', got " +
                                 jsonTypeName(pj["resource_param"]));
                    ok = false;
                } else {
                    std::string rp = pj["resource_param"].get<std::string>();
                    if (!seen_resource_params_on_recipe.insert(rp).second) {
                        addError("V-PROF-4", file, pptr + "/resource_param",
                                 "more than one recipe port references resource_param '" + rp + "'");
                        ok = false;
                    }
                    port.resource_param = rp;
                    m_usedParameters.insert(rp);
                }
            }

            if (has_rexpr) {
                if (!pj["resource_expr"].is_string()) {
                    addError("V-STRUCT-2", file, pptr + "/resource_expr",
                             "expected string for 'resource_expr', got " +
                                 jsonTypeName(pj["resource_expr"]));
                    ok = false;
                } else {
                    port.resource_expr = pj["resource_expr"].get<std::string>();
                }
            }

            if (!pj.contains("amount") || !pj["amount"].is_number()) {
                addError("V-STRUCT-2", file, pptr + "/amount",
                         "recipe port requires numeric 'amount'");
                ok = false;
            } else {
                double amt = pj["amount"].get<double>();
                if (!std::isfinite(amt) || amt <= 0.0) {
                    addError("V-NUM-2", file, pptr + "/amount",
                             "amount must be > 0 (use 'setup' for items that are not consumed)");
                    ok = false;
                } else {
                    port.amount = amt;
                }
            }

            if (pj.contains("chance")) {
                if (!pj["chance"].is_number()) {
                    addError("V-STRUCT-2", file, pptr + "/chance",
                             "expected number for 'chance', got " + jsonTypeName(pj["chance"]));
                    ok = false;
                } else {
                    double ch = pj["chance"].get<double>();
                    if (!std::isfinite(ch) || ch <= 0.0 || ch > 1.0) {
                        addError("V-NUM-3", file, pptr + "/chance",
                                 "chance " + std::to_string(ch) + " outside (0, 1]");
                        ok = false;
                    } else {
                        port.chance = ch;
                    }
                }
            }

            if (pj.contains("catalyst")) {
                if (!pj["catalyst"].is_number()) {
                    addError("V-STRUCT-2", file, pptr + "/catalyst",
                             "expected number for 'catalyst', got " + jsonTypeName(pj["catalyst"]));
                    ok = false;
                } else {
                    double cat = pj["catalyst"].get<double>();
                    if (!std::isfinite(cat) || cat < 0.0 || cat > port.amount) {
                        addError("V-NUM-3", file, pptr + "/catalyst",
                                 "catalyst " + std::to_string(cat) + " outside [0, amount]");
                        ok = false;
                    } else {
                        port.catalyst = cat;
                    }
                }
            }

            if (pj.contains("attrs")) {
                if (!validateEntityAttrs(
                        "port", "/attributes/port",
                        m_pkg.attributes["port"], m_failedAttrs["port"],
                        pj["attrs"], file, pptr + "/attrs",
                        port.attrs, out_cascade_root)) {
                    ok = false;
                }
            }

            if (pj.contains("enabled")) {
                const json& en_j = pj["enabled"];
                if (en_j.is_boolean()) {
                    port.enabled_override.is_present = true;
                    port.enabled_override.is_literal = true;
                    port.enabled_override.literal_value = en_j.get<bool>();
                } else if (en_j.is_string()) {
                    port.enabled_override.is_present = true;
                    port.enabled_override.is_literal = false;
                    port.enabled_override.expr_src = en_j.get<std::string>();
                } else {
                    addError("V-STRUCT-2", file, pptr + "/enabled",
                             "expected bool or expression string for 'enabled', got " +
                                 jsonTypeName(en_j));
                    ok = false;
                }
            }

            if (pj.contains("amount_expr")) {
                if (!pj["amount_expr"].is_string()) {
                    addError("V-STRUCT-2", file, pptr + "/amount_expr",
                             "expected expression string for 'amount_expr', got " +
                                 jsonTypeName(pj["amount_expr"]));
                    ok = false;
                } else {
                    port.amount_expr_override = pj["amount_expr"].get<std::string>();
                }
            }
        } else {
            addError("V-STRUCT-2", file, makePptr(),
                     "expected tuple array or object for recipe port, got " + jsonTypeName(pj));
            ok = false;
            continue;
        }

        if (resolved_res_idx != static_cast<size_t>(-1)) {
            const std::string& rkind = m_pkg.resources[resolved_res_idx].kind;
            if (rkind == "item") {
                out_items_total += port.amount;
            } else if (rkind == "fluid") {
                out_fluids_total += port.amount;
            }
        } else if (port.res.has_value()) {
            if (const Resource* rptr = m_pkg.findResource(*port.res)) {
                if (rptr->kind == "item") {
                    out_items_total += port.amount;
                } else if (rptr->kind == "fluid") {
                    out_fluids_total += port.amount;
                }
            }
        }
        if (!port.res.has_value() || port.resource_param.has_value() ||
            port.resource_expr.has_value() || port.enabled_override.is_present ||
            port.amount_expr_override.has_value()) {
            out_needs_profile_compile = true;
        }
        out_ports.push_back(std::move(port));
    }

    // V-W-3: Same static resource twice in one recipe's in (or out) with identical
    // chance, catalyst, attrs, enabled, and amount_expr (§9.2 & R2-13)
    for (size_t i = 0; i < out_ports.size(); ++i) {
        const RecipePort& p1 = out_ports[i];
        if (!p1.res.has_value() || p1.resource_param.has_value() || p1.resource_expr.has_value()) {
            continue;
        }
        for (size_t j = 0; j < i; ++j) {
            const RecipePort& p0 = out_ports[j];
            if (!p0.res.has_value() || p0.resource_param.has_value() || p0.resource_expr.has_value()) {
                continue;
            }
            if (*p0.res == *p1.res &&
                p0.chance == p1.chance &&
                p0.catalyst == p1.catalyst &&
                p0.attrs.size() == p1.attrs.size() &&
                p0.enabled_override.is_present == p1.enabled_override.is_present &&
                p0.enabled_override.is_literal == p1.enabled_override.is_literal &&
                p0.enabled_override.literal_value == p1.enabled_override.literal_value &&
                p0.enabled_override.expr_src == p1.enabled_override.expr_src &&
                p0.amount_expr_override == p1.amount_expr_override) {
                bool same_attrs = true;
                for (const auto& [ak, av] : p0.attrs) {
                    auto it = p1.attrs.find(ak);
                    if (it == p1.attrs.end() || it->second.data != av.data) {
                        same_attrs = false;
                        break;
                    }
                }
                if (same_attrs) {
                    addWarning("V-W-3", file, base_ptr,
                               "resource '" + *p1.res + "' listed twice",
                               *p1.res,
                               "recipes/" + recipe_id + "/" + dir + "/" + *p1.res);
                    break;
                }
            }
        }
    }

    return ok && out_cascade_root.empty();
}

bool PackageLoader::validateAndCompileRecipeForProfile(
    Recipe& rec,
    const Profile& prof,
    const std::string& rep_machine_id,
    const std::string& file,
    const std::string& rec_ptr,
    const expr::CompileEnv& base_env,
    const std::unordered_set<std::string>& rec_resource_params,
    CompiledRecipeProfile& out_compiled,
    std::unordered_set<std::string>& out_formula_params,
    std::string& out_cascade_root) {
    bool ok = true;
    const std::string suffix = " in profile '" + prof.id + "' (machine '" + rep_machine_id + "')";

    // Check recipe port resource_param against prof.params (V-PROF-4)
    auto checkPortResourceParam = [&](const std::vector<RecipePort>& ports, const char* dir_key) {
        for (size_t i = 0; i < ports.size(); ++i) {
            if (!ports[i].resource_param.has_value()) continue;
            const std::string& rp = *ports[i].resource_param;
            std::string pptr = rec_ptr + "/" + dir_key + "/" + std::to_string(i) + "/resource_param";
            const ParameterDef* pdef = m_pkg.findParameter(rp);
            if (pdef == nullptr) {
                if (m_failedParameters.count(rp)) {
                    setCause(out_cascade_root, "parameter:" + rp);
                    ok = false;
                    continue;
                }
                addError("V-PROF-4", file, pptr,
                         "'" + rp + "' is not a defined resource_choice parameter" + suffix, 0, 0, rp);
                ok = false;
                continue;
            }
            bool in_prof = std::find(prof.params.begin(), prof.params.end(), rp) != prof.params.end();
            if (!in_prof || pdef->type != ParameterType::ResourceChoice) {
                addError("V-PROF-4", file, pptr,
                         "'" + rp + "' is not a resource_choice parameter" + suffix, 0, 0, rp);
                ok = false;
            }
        }
    };

    checkPortResourceParam(rec.in, "in");
    checkPortResourceParam(rec.out, "out");
    if (!ok || !out_cascade_root.empty()) return false;

    auto checkFormulaParamUsage = [&](const expr::CompiledExpr& cexpr, const std::string& ptr) -> bool {
        for (const std::string& rp : cexpr.referenced_params) {
            const ParameterDef* pdef = m_pkg.findParameter(rp);
            if (pdef != nullptr && (pdef->is_port_bound || rec_resource_params.count(rp) > 0)) {
                addError("V-PROF-4", file, ptr,
                         "port-bound parameter '" + rp +
                             "' cannot be used outside a recipe port's resource_param", 0, 0, rp);
                return false;
            }
            out_formula_params.insert(rp);
        }
        return true;
    };

    // 1. Overrides: let (V-OVR-1, V-OVR-2)
    // Only copy `base_env` when the recipe actually overrides `let`; pure-data recipes
    // share `base_env` via `compileCachedWithProfile` without per-recipe env copies.
    const bool has_let_overrides = !rec.overrides.let.empty();
    std::optional<expr::CompileEnv> prof_env;
    if (has_let_overrides) {
        prof_env = base_env;
        prof_env->profile_id = prof.id;
        prof_env->check_profile_params = true;
        prof_env->profile_params = prof.params;
        prof_env->let_types = prof.let_types;

        out_compiled.has_let_overrides = true;
        expr::LetCompileResult let_res = expr::compileLetMap(
            prof.let, *prof_env, rec.overrides.let, &prof.let_types);
        if (!let_res.ok) {
            for (const auto& cerr : let_res.errors) {
                if (auto cause = findSecondaryCompileCause(cerr)) {
                    setCause(out_cascade_root, *cause);
                    return false;
                }
                std::string err_ptr = rec_ptr + "/overrides/let";
                if (!cerr.offending_symbol.empty() && rec.overrides.let.count(cerr.offending_symbol)) {
                    err_ptr += "/" + cerr.offending_symbol;
                }
                std::string rule_id = (cerr.rule_id == "V-OVR-1") ? "V-OVR-1" : "V-OVR-2";
                addCompileError(cerr, file, err_ptr, rule_id, suffix);
            }
            return false;
        }
        for (const auto& [lname, cexpr] : let_res.compiled_lets) {
            if (auto cause = findFailedEntityCause(cexpr)) {
                setCause(out_cascade_root, *cause);
                return false;
            }
            if (!checkFormulaParamUsage(cexpr, rec_ptr + "/overrides/let/" + lname)) {
                return false;
            }
            recordExprUsage(cexpr);
        }
        out_compiled.let_evaluation_order = std::move(let_res.evaluation_order);
        out_compiled.compiled_lets = std::move(let_res.compiled_lets);
        prof_env->let_types = std::move(let_res.let_types);
    }

    const bool allow_cache = !has_let_overrides;

    auto compileOverrideFormula = [&](const std::string& expr_src,
                                      const std::string& ptr,
                                      expr::ExprContext ctx,
                                      expr::ExpectedType expected_t,
                                      bool port_has_base_res,
                                      bool is_res_expr,
                                      expr::CompiledExpr& out_cexpr) -> bool {
        expr::CompileResult res;
        if (allow_cache) {
            res = compileCachedWithProfile(
                prof, base_env, ctx, expected_t, port_has_base_res, expr_src, true);
        } else {
            expr::CompileEnv env = *prof_env;
            env.context = ctx;
            env.port_has_base_resource = port_has_base_res;
            res = expr::compile(expr_src, env, expected_t);
        }
        if (!res.ok) {
            if (auto cause = findSecondaryCompileCause(res.error)) {
                setCause(out_cascade_root, *cause);
                return false;
            }
            std::string rule_id =
                (res.error.rule_id == "V-REF-1" || res.error.rule_id == "V-EXPR-3")
                    ? res.error.rule_id
                    : "V-OVR-2";
            addCompileError(res.error, file, ptr, rule_id, suffix);
            return false;
        }
        if (auto cause = findFailedEntityCause(res.expr)) {
            setCause(out_cascade_root, *cause);
            return false;
        }
        if (!checkFormulaParamUsage(res.expr, ptr)) {
            return false;
        }
        recordExprUsage(res.expr, is_res_expr);
        out_cexpr = std::move(res.expr);
        return true;
    };

    // 2. Overrides: requires
    for (size_t i = 0; i < rec.overrides.requires_rules.size(); ++i) {
        RequireRule rule = rec.overrides.requires_rules[i];
        std::string rptr = rec_ptr + "/overrides/requires/" + std::to_string(i) + "/expr";
        if (!compileOverrideFormula(
                rule.expr_src, rptr, expr::ExprContext::PreSolveLet,
                expr::ExpectedType::Bool, false, false, rule.compiled_expr)) {
            if (!out_cascade_root.empty()) return false;
            ok = false;
        } else {
            out_compiled.extra_requires.push_back(std::move(rule));
        }
    }

    // 3. Overrides: craft_time, input_amount, output_amount
    auto hasAllApplicableBaseRes = [&](const std::vector<RecipePort>& ports, auto&& pred) -> bool {
        bool any_applicable = false;
        for (const RecipePort& p : ports) {
            if (!pred(p)) continue;
            any_applicable = true;
            if (!p.res.has_value()) return false;
        }
        return any_applicable;
    };

    if (rec.overrides.craft_time.has_value()) {
        expr::CompiledExpr cexpr;
        if (!compileOverrideFormula(
                *rec.overrides.craft_time, rec_ptr + "/overrides/craft_time",
                expr::ExprContext::PreSolveCraftTime, expr::ExpectedType::Number,
                false, false, cexpr)) {
            if (!out_cascade_root.empty()) return false;
            ok = false;
        } else {
            out_compiled.craft_time_override = std::move(cexpr);
        }
    }
    if (rec.overrides.input_amount.has_value()) {
        const bool in_amt_base_res = hasAllApplicableBaseRes(
            rec.in, [](const RecipePort& p) { return !p.amount_expr_override.has_value(); });
        expr::CompiledExpr cexpr;
        if (!compileOverrideFormula(
                *rec.overrides.input_amount, rec_ptr + "/overrides/input_amount",
                expr::ExprContext::RecipePortFormula, expr::ExpectedType::Number,
                in_amt_base_res, false, cexpr)) {
            if (!out_cascade_root.empty()) return false;
            ok = false;
        } else {
            out_compiled.input_amount_override = std::move(cexpr);
        }
    }
    if (rec.overrides.output_amount.has_value()) {
        const bool out_amt_base_res = hasAllApplicableBaseRes(
            rec.out, [](const RecipePort& p) { return !p.amount_expr_override.has_value(); });
        expr::CompiledExpr cexpr;
        if (!compileOverrideFormula(
                *rec.overrides.output_amount, rec_ptr + "/overrides/output_amount",
                expr::ExprContext::RecipePortFormula, expr::ExpectedType::Number,
                out_amt_base_res, false, cexpr)) {
            if (!out_cascade_root.empty()) return false;
            ok = false;
        } else {
            out_compiled.output_amount_override = std::move(cexpr);
        }
    }

    auto compileOverrideBool = [&](const BoolOrExpr& src_be,
                                   const std::string& ptr,
                                   bool port_has_base_res,
                                   BoolOrExpr& out_be) {
        if (!src_be.is_present) return;
        out_be = src_be;
        if (!src_be.is_literal) {
            if (!compileOverrideFormula(
                    src_be.expr_src, ptr, expr::ExprContext::RecipePortFormula,
                    expr::ExpectedType::Bool, port_has_base_res, false, out_be.compiled_expr)) {
                if (out_cascade_root.empty()) ok = false;
            }
        }
    };

    bool port_enabled_any = false;
    bool port_enabled_has_base = true;
    auto accumulateEnabledSide = [&](const std::vector<RecipePort>& ports, bool side_ovr_present) {
        if (side_ovr_present) return;
        for (const RecipePort& p : ports) {
            if (p.enabled_override.is_present) continue;
            port_enabled_any = true;
            if (!p.res.has_value()) {
                port_enabled_has_base = false;
            }
        }
    };
    accumulateEnabledSide(rec.in, rec.overrides.input_enabled.is_present);
    accumulateEnabledSide(rec.out, rec.overrides.output_enabled.is_present);

    compileOverrideBool(
        rec.overrides.port_enabled, rec_ptr + "/overrides/port_enabled",
        port_enabled_any && port_enabled_has_base,
        out_compiled.port_enabled_override);
    compileOverrideBool(
        rec.overrides.input_enabled, rec_ptr + "/overrides/input_enabled",
        hasAllApplicableBaseRes(
            rec.in, [](const RecipePort& p) { return !p.enabled_override.is_present; }),
        out_compiled.input_enabled_override);
    compileOverrideBool(
        rec.overrides.output_enabled, rec_ptr + "/overrides/output_enabled",
        hasAllApplicableBaseRes(
            rec.out, [](const RecipePort& p) { return !p.enabled_override.is_present; }),
        out_compiled.output_enabled_override);
    if (!out_cascade_root.empty()) return false;

    // 4. Overrides: metrics
    for (const std::string& mid : rec.overrides.metric_order) {
        ProfileMetricEntry mentry = rec.overrides.metrics.at(mid);
        std::string mptr = rec_ptr + "/overrides/metrics/" + mid;
        if (mentry.enabled.is_present && !mentry.enabled.is_literal) {
            if (!compileOverrideFormula(
                    mentry.enabled.expr_src, mptr + "/enabled",
                    expr::ExprContext::PreSolveAfterCraftTime, expr::ExpectedType::Bool,
                    false, false, mentry.enabled.compiled_expr)) {
                if (!out_cascade_root.empty()) return false;
                ok = false;
                continue;
            }
        }
        expr::ExprContext mctx = (mentry.form == MetricFormKind::Value)
            ? expr::ExprContext::PostSolveMetricValue
            : expr::ExprContext::PreSolveAfterCraftTime;
        if (!compileOverrideFormula(
                mentry.expr_src, mptr, mctx, expr::ExpectedType::Number,
                false, false, mentry.compiled_expr)) {
            if (!out_cascade_root.empty()) return false;
            ok = false;
            continue;
        }
        out_compiled.metric_override_order.push_back(mid);
        out_compiled.metric_overrides[mid] = std::move(mentry);
    }

    // 5. Recipe port formulas (resource_expr, enabled, amount_expr)
    auto compilePortsForProfile = [&](const std::vector<RecipePort>& ports,
                                      const char* dir_key,
                                      std::vector<CompiledRecipePort>& out_cports) {
        out_cports.resize(ports.size());
        for (size_t i = 0; i < ports.size(); ++i) {
            const RecipePort& p = ports[i];
            CompiledRecipePort& cp = out_cports[i];
            std::string pptr = rec_ptr + "/" + dir_key + "/" + std::to_string(i);
            const bool has_base_res = p.res.has_value();

            if (p.resource_expr.has_value()) {
                cp.has_resource_expr = true;
                if (!compileOverrideFormula(
                        *p.resource_expr, pptr + "/resource_expr",
                        expr::ExprContext::RecipePortResourceExpr,
                        expr::ExpectedType::ResourceOrString,
                        has_base_res, true, cp.compiled_resource_expr)) {
                    if (!out_cascade_root.empty()) return;
                    ok = false;
                }
            }
            if (p.enabled_override.is_present) {
                cp.compiled_enabled = p.enabled_override;
                if (!p.enabled_override.is_literal) {
                    if (!compileOverrideFormula(
                            p.enabled_override.expr_src, pptr + "/enabled",
                            expr::ExprContext::RecipePortFormula,
                            expr::ExpectedType::Bool,
                            has_base_res, false, cp.compiled_enabled.compiled_expr)) {
                        if (!out_cascade_root.empty()) return;
                        ok = false;
                    }
                }
            }
            if (p.amount_expr_override.has_value()) {
                cp.has_amount_expr = true;
                if (!compileOverrideFormula(
                        *p.amount_expr_override, pptr + "/amount_expr",
                        expr::ExprContext::RecipePortFormula,
                        expr::ExpectedType::Number,
                        has_base_res, false, cp.compiled_amount_expr)) {
                    if (!out_cascade_root.empty()) return;
                    ok = false;
                }
            }
        }
    };

    compilePortsForProfile(rec.in, "in", out_compiled.in_ports);
    if (!out_cascade_root.empty()) return false;
    compilePortsForProfile(rec.out, "out", out_compiled.out_ports);
    if (!out_cascade_root.empty()) return false;

    // 6. Validate profile-level port formulas using port.base_resource against ports without 'res'
    auto checkProfilePortBaseResource = [&](const std::vector<RecipePort>& ports,
                                            const char* dir_key,
                                            bool is_in) {
        const expr::CompiledExpr& prof_amt = is_in
            ? prof.compiled_input_amount
            : prof.compiled_output_amount;
        const bool has_amt_ovr = is_in
            ? rec.overrides.input_amount.has_value()
            : rec.overrides.output_amount.has_value();
        const BoolOrExpr& prof_side_en = is_in ? prof.input_enabled : prof.output_enabled;
        const bool has_side_en_ovr = is_in
            ? rec.overrides.input_enabled.is_present
            : rec.overrides.output_enabled.is_present;

        for (size_t i = 0; i < ports.size(); ++i) {
            const RecipePort& p = ports[i];
            if (p.res.has_value()) continue;
            const std::string pptr = rec_ptr + "/" + dir_key + "/" + std::to_string(i);

            if (!p.amount_expr_override.has_value() && !has_amt_ovr &&
                prof_amt.references_port_base_resource) {
                addError("V-EXPR-3", file, pptr,
                         "'port.base_resource' in profile '" + prof.id + "' " +
                             std::string(is_in ? "input_amount" : "output_amount") +
                             " requires static 'res' on recipe port" + suffix);
                ok = false;
            }

            if (!p.enabled_override.is_present && !has_side_en_ovr &&
                !rec.overrides.port_enabled.is_present) {
                const BoolOrExpr* eff_prof_en = nullptr;
                const char* en_name = nullptr;
                if (prof_side_en.is_present) {
                    eff_prof_en = &prof_side_en;
                    en_name = is_in ? "input_enabled" : "output_enabled";
                } else if (prof.port_enabled.is_present) {
                    eff_prof_en = &prof.port_enabled;
                    en_name = "port_enabled";
                }
                if (eff_prof_en != nullptr && !eff_prof_en->is_literal &&
                    eff_prof_en->compiled_expr.references_port_base_resource) {
                    addError("V-EXPR-3", file, pptr,
                             "'port.base_resource' in profile '" + prof.id + "' " + en_name +
                                 " requires static 'res' on recipe port" + suffix);
                    ok = false;
                }
            }
        }
    };
    checkProfilePortBaseResource(rec.in, "in", true);
    checkProfilePortBaseResource(rec.out, "out", false);

    return ok && out_cascade_root.empty();
}

void PackageLoader::runStage8() {
    static const std::vector<std::string> kRecipeKeys = {
        "attrs", "category", "id", "in", "machines", "name",
        "notes", "out", "overrides", "setup", "time", "visible_if"
    };
    static const std::vector<std::string> kOverrideKeys = {
        "craft_time", "input_amount", "input_enabled", "let", "metrics",
        "notes", "output_amount", "output_enabled", "port_enabled", "requires"
    };
    static const std::vector<std::string> kRequireKeys = {"expr", "message", "notes"};
    static const std::vector<std::string> kMetricEntryKeys = {
        "enabled", "notes", "per_craft", "per_machine", "value"
    };

    expr::CompileEnv base_env = buildBaseCompileEnv();
    std::unordered_map<std::string, size_t> first_seen_rec;
    std::unordered_set<std::string> params_used_as_recipe_port_param;
    std::unordered_set<std::string> params_used_outside_resource_param;
    m_resourceUsedFlags.assign(m_pkg.resources.size(), 0);
    m_machineUsedFlags.assign(m_pkg.machines.size(), 0);
    std::unordered_set<std::string> used_categories;
    used_categories.reserve(m_pkg.category_to_machines.size());

    auto collectParamRefs = [&](const expr::CompiledExpr& cexpr) {
        if (!cexpr.isValid()) return;
        for (const std::string& rp : cexpr.referenced_params) {
            params_used_outside_resource_param.insert(rp);
        }
    };
    auto collectFromParamList = [&](const std::vector<ParameterDef>& defs) {
        for (const ParameterDef& pdef : defs) {
            collectParamRefs(pdef.min.compiled_expr);
            collectParamRefs(pdef.max.compiled_expr);
            collectParamRefs(pdef.count.compiled_expr);
            collectParamRefs(pdef.visible_if.compiled_expr);
            collectParamRefs(pdef.allowed_if.compiled_expr);
        }
    };
    collectFromParamList(m_pkg.parameters);
    collectFromParamList(m_pkg.globals);
    for (const Profile& prof : m_pkg.profiles) {
        for (const auto& [_, cexpr] : prof.compiled_lets) {
            collectParamRefs(cexpr);
        }
        for (const RequireRule& r : prof.requires_rules) {
            collectParamRefs(r.compiled_expr);
        }
        collectParamRefs(prof.compiled_craft_time);
        collectParamRefs(prof.compiled_input_amount);
        collectParamRefs(prof.compiled_output_amount);
        collectParamRefs(prof.port_enabled.compiled_expr);
        collectParamRefs(prof.input_enabled.compiled_expr);
        collectParamRefs(prof.output_enabled.compiled_expr);
        for (const ExtraPortDef& ep : prof.extra_ports) {
            if (ep.resource_param.has_value()) {
                params_used_outside_resource_param.insert(*ep.resource_param);
            }
            collectParamRefs(ep.compiled_resource_expr);
            collectParamRefs(ep.compiled_amount);
            collectParamRefs(ep.enabled.compiled_expr);
        }
        for (const auto& [_, mentry] : prof.metrics) {
            collectParamRefs(mentry.compiled_expr);
            collectParamRefs(mentry.enabled.compiled_expr);
        }
    }

    first_seen_rec.reserve(m_rawRecipes.size());
    m_pkg.recipes.reserve(m_rawRecipes.size());
    m_pkg.recipe_index.reserve(m_rawRecipes.size());

    std::unordered_set<std::string> seen_resource_params_on_recipe;
    std::unordered_set<std::string> recipe_formula_params;
    std::string last_recipe_file;
    size_t last_recipe_file_idx = static_cast<size_t>(-1);
    std::vector<std::string_view> unknown_keys;

    for (size_t raw_idx = 0; raw_idx < m_rawRecipes.size(); ++raw_idx) {
        if ((raw_idx & 1023u) == 0 && checkCancelled()) {
            return;
        }
        if ((raw_idx & 2047u) == 0 && !m_rawRecipes.empty()) {
            const float frac = 0.50f + 0.40f *
                (static_cast<float>(raw_idx) / static_cast<float>(m_rawRecipes.size()));
            reportProgress("Validating recipes", frac);
        }
        const RawArrayItem& item = m_rawRecipes[raw_idx];
        seen_resource_params_on_recipe.clear();
        recipe_formula_params.clear();
        if (!item.value.is_object()) {
            addError("V-STRUCT-2", item.file, item.json_pointer,
                     "expected object for recipe, got " + jsonTypeName(item.value));
            continue;
        }
        const json& rj = item.value;
        const size_t errors_before = m_report.errors.size();

        // Single pass over ordered_json keys: extract field pointers + collect unknown keys.
        const json* j_id = nullptr;
        const json* j_name = nullptr;
        const json* j_time = nullptr;
        const json* j_category = nullptr;
        const json* j_machines = nullptr;
        const json* j_setup = nullptr;
        const json* j_attrs = nullptr;
        const json* j_in = nullptr;
        const json* j_out = nullptr;
        const json* j_overrides = nullptr;
        const json* j_visible_if = nullptr;
        const json* j_notes = nullptr;
        unknown_keys.clear();

        for (auto it = rj.begin(); it != rj.end(); ++it) {
            const std::string& k = it.key();
            if (k == "id") {
                j_id = &it.value();
            } else if (k == "name") {
                j_name = &it.value();
            } else if (k == "time") {
                j_time = &it.value();
            } else if (k == "category") {
                j_category = &it.value();
            } else if (k == "machines") {
                j_machines = &it.value();
            } else if (k == "setup") {
                j_setup = &it.value();
            } else if (k == "attrs") {
                j_attrs = &it.value();
            } else if (k == "in") {
                j_in = &it.value();
            } else if (k == "out") {
                j_out = &it.value();
            } else if (k == "overrides") {
                j_overrides = &it.value();
            } else if (k == "visible_if") {
                j_visible_if = &it.value();
            } else if (k == "notes") {
                j_notes = &it.value();
            } else {
                unknown_keys.push_back(k);
            }
        }

        const std::string_view scope_id =
            (j_id != nullptr && j_id->is_string() && !j_id->get_ref<const std::string&>().empty())
                ? std::string_view(j_id->get_ref<const std::string&>())
                : std::string_view{};
        LazyEntityScope entity_scope(m_currentEntityPrefix, m_currentEntityId, "recipe:", scope_id);

        bool ok = true;
        for (std::string_view uk : unknown_keys) {
            std::string kstr(uk);
            std::string ptr = (item.json_pointer == "/") ? ("/" + kstr) : (item.json_pointer + "/" + kstr);
            addError("V-STRUCT-1", item.file, ptr, formatUnknownFieldMessage(kstr, kRecipeKeys), 0, 0, kstr);
            ok = false;
        }
        if (j_notes != nullptr && !j_notes->is_string()) {
            std::string ptr = (item.json_pointer == "/") ? "/notes" : (item.json_pointer + "/notes");
            addError("V-STRUCT-2", item.file, ptr,
                     "expected string for 'notes', got " + jsonTypeName(*j_notes), 0, 0, "notes");
            ok = false;
        }
        std::string cascade_root;

        std::string id;
        if (j_id == nullptr) {
            addError("V-ID-1", item.file, item.json_pointer + "/id", "missing required recipe 'id'");
            ok = false;
        } else if (!j_id->is_string()) {
            addError("V-STRUCT-2", item.file, item.json_pointer + "/id",
                     "expected string for recipe 'id', got " + jsonTypeName(*j_id));
            ok = false;
        } else {
            id = j_id->get_ref<const std::string&>();
            if (!expr::isValidSlugId(id)) {
                addError("V-ID-1", item.file, item.json_pointer + "/id",
                         "invalid recipe id '" + id + "' (must match [a-z0-9_-]+)", 0, 0, id);
                ok = false;
            }
        }

        if (!id.empty()) {
            auto [seen_it, inserted] = first_seen_rec.emplace(id, raw_idx);
            if (!inserted) {
                const RawArrayItem& first = m_rawRecipes[seen_it->second];
                addError("V-ID-2", item.file, item.json_pointer + "/id",
                         "duplicate recipe id '" + id + "' (first defined at " +
                             first.file + ": " + first.json_pointer + ")",
                         0, 0, id);
                markDropped("recipes", id);
                continue;
            }
        }

        Recipe rec;
        rec.id = id;
        rec.name = id;

        if (j_name != nullptr) {
            if (!j_name->is_string()) {
                addError("V-STRUCT-2", item.file, item.json_pointer + "/name",
                         "expected string for 'name', got " + jsonTypeName(*j_name));
                ok = false;
            } else {
                rec.name = j_name->get_ref<const std::string&>();
            }
        }

        if (j_time == nullptr) {
            addError("V-STRUCT-2", item.file, item.json_pointer + "/time",
                     "recipe requires 'time'");
            ok = false;
        } else if (!j_time->is_number()) {
            addError("V-STRUCT-2", item.file, item.json_pointer + "/time",
                     "expected number for 'time', got " + jsonTypeName(*j_time));
            ok = false;
        } else {
            double t = j_time->get<double>();
            if (!std::isfinite(t) || t <= 0.0) {
                addError("V-NUM-1", item.file, item.json_pointer + "/time",
                         "must be > 0, got " + std::to_string(t));
                ok = false;
            } else {
                rec.time_raw = t;
                rec.time_seconds = (m_pkg.units.recipe_time == RecipeTimeUnit::Ticks)
                    ? (t / m_pkg.units.ticks_per_second)
                    : t;
            }
        }

        // V-REF-2 & V-REF-3: category vs machines
        const bool has_cat = (j_category != nullptr);
        const bool has_machs = (j_machines != nullptr);
        if (has_cat == has_machs) {
            addError("V-REF-2", item.file, item.json_pointer,
                     "specify exactly one of 'category' or 'machines'");
            ok = false;
        } else if (has_cat) {
            if (!j_category->is_string()) {
                addError("V-STRUCT-2", item.file, item.json_pointer + "/category",
                         "expected string for 'category', got " + jsonTypeName(*j_category));
                ok = false;
            } else {
                const std::string& cat = j_category->get_ref<const std::string&>();
                if (!expr::isValidSlugId(cat)) {
                    addError("V-ID-1", item.file, item.json_pointer + "/category",
                             "invalid category '" + cat + "' (must match [a-z0-9_-]+)", 0, 0, cat);
                    ok = false;
                } else {
                    rec.category = cat;
                    auto it = m_pkg.category_to_machines.find(cat);
                    if (it == m_pkg.category_to_machines.end() || it->second.empty()) {
                        if (m_categoriesOfFailedMachines.count(cat)) {
                            auto cause_it = m_failedCategoryCause.find(cat);
                            setCause(cascade_root,
                                     cause_it != m_failedCategoryCause.end() ? cause_it->second : std::string{});
                            ok = false;
                        } else {
                            addError("V-REF-3", item.file, item.json_pointer,
                                     "no machine has category '" + cat + "'", 0, 0, cat);
                            ok = false;
                        }
                    } else {
                        rec.compatible_machine_ids = it->second;
                        rec.compatible_profile_ids = m_pkg.category_to_profiles.at(cat);
                        if (used_categories.insert(cat).second) {
                            for (const auto& mid : rec.compatible_machine_ids) {
                                auto mit = m_pkg.machine_index.find(mid);
                                if (mit != m_pkg.machine_index.end()) {
                                    m_machineUsedFlags[mit->second] = 1;
                                }
                            }
                        }
                    }
                }
            }
        } else if (has_machs) {
            if (!j_machines->is_array()) {
                addError("V-STRUCT-2", item.file, item.json_pointer + "/machines",
                         "expected array for 'machines', got " + jsonTypeName(*j_machines));
                ok = false;
            } else if (j_machines->empty()) {
                addError("V-REF-3", item.file, item.json_pointer + "/machines",
                         "recipe 'machines' list cannot be empty");
                ok = false;
            } else {
                std::string first_failed_machine;
                for (size_t mi = 0; mi < j_machines->size(); ++mi) {
                    const json& me = (*j_machines)[mi];
                    if (!me.is_string()) {
                        addError("V-STRUCT-2", item.file,
                                 item.json_pointer + "/machines/" + std::to_string(mi),
                                 "expected machine id string, got " + jsonTypeName(me));
                        ok = false;
                        continue;
                    }
                    const std::string& mid = me.get_ref<const std::string&>();
                    auto mit = m_pkg.machine_index.find(mid);
                    if (mit == m_pkg.machine_index.end()) {
                        if (m_failedMachines.count(mid)) {
                            if (first_failed_machine.empty()) {
                                first_failed_machine = mid;
                            }
                        } else {
                            addError("V-REF-2", item.file,
                                     item.json_pointer + "/machines/" + std::to_string(mi),
                                     "unknown machine '" + mid + "'", 0, 0, mid);
                            ok = false;
                        }
                    } else {
                        const Machine& machObj = m_pkg.machines[mit->second];
                        rec.explicit_machines.push_back(mid);
                        addUnique(rec.compatible_machine_ids, mid);
                        addUnique(rec.compatible_profile_ids, machObj.profile);
                        m_machineUsedFlags[mit->second] = 1;
                    }
                }
                if (rec.compatible_machine_ids.empty() && !first_failed_machine.empty()) {
                    setCause(cascade_root, "machine:" + first_failed_machine);
                    ok = false;
                }
            }
        }

        // setup
        if (j_setup != nullptr) {
            if (!j_setup->is_array()) {
                addError("V-STRUCT-2", item.file, item.json_pointer + "/setup",
                         "expected array for 'setup', got " + jsonTypeName(*j_setup));
                ok = false;
            } else {
                rec.setup.reserve(j_setup->size());
                for (size_t si = 0; si < j_setup->size(); ++si) {
                    const json& se = (*j_setup)[si];
                    if (!se.is_array() || se.size() != 2 || !se[0].is_string() || !se[1].is_number()) {
                        addError("V-STRUCT-2", item.file,
                                 item.json_pointer + "/setup/" + std::to_string(si),
                                 "setup item must be a [resource, amount] tuple");
                        ok = false;
                        continue;
                    }
                    const std::string& s_res = se[0].get_ref<const std::string&>();
                    double s_amt = se[1].get<double>();
                    auto srit = m_pkg.resource_index.find(s_res);
                    if (srit == m_pkg.resource_index.end()) {
                        if (m_failedResources.count(s_res)) {
                            setCause(cascade_root, "resource:" + s_res);
                            ok = false;
                        } else {
                            addError("V-REF-1", item.file,
                                     item.json_pointer + "/setup/" + std::to_string(si) + "/0",
                                     "unknown resource '" + s_res + "'", 0, 0, s_res);
                            ok = false;
                        }
                    } else {
                        m_resourceUsedFlags[srit->second] = 1;
                    }
                    if (!std::isfinite(s_amt) || s_amt <= 0.0) {
                        addError("V-NUM-2", item.file,
                                 item.json_pointer + "/setup/" + std::to_string(si) + "/1",
                                 "setup amount must be > 0");
                        ok = false;
                    }
                    rec.setup.push_back(SetupItem{s_res, s_amt});
                }
            }
        }

        // attrs
        if (j_attrs != nullptr) {
            if (!validateEntityAttrs(
                    "recipe", "/attributes/recipe",
                    m_pkg.attributes["recipe"], m_failedAttrs["recipe"],
                    *j_attrs, item.file, item.json_pointer + "/attrs",
                    rec.attrs, cascade_root)) {
                ok = false;
            }
        }

        // in and out ports
        bool has_dynamic_or_expr_ports = false;
        if (j_in != nullptr) {
            if (!parseRecipePortList(
                    *j_in, rec.id, "in", item.file, item.json_pointer + "/in",
                    rec.in, seen_resource_params_on_recipe,
                    rec.input_items_total, rec.input_fluids_total,
                    has_dynamic_or_expr_ports, cascade_root)) {
                ok = false;
            }
        }
        if (j_out != nullptr) {
            if (!parseRecipePortList(
                    *j_out, rec.id, "out", item.file, item.json_pointer + "/out",
                    rec.out, seen_resource_params_on_recipe,
                    rec.output_items_total, rec.output_fluids_total,
                    has_dynamic_or_expr_ports, cascade_root)) {
                ok = false;
            }
        }

        if (!seen_resource_params_on_recipe.empty()) {
            auto validateRecipeResourceParamPorts = [&](const std::vector<RecipePort>& ports, const char* dir_key) {
                for (size_t i = 0; i < ports.size(); ++i) {
                    const RecipePort& p = ports[i];
                    if (!p.resource_param.has_value()) continue;
                    const std::string rpPtr =
                        item.json_pointer + "/" + dir_key + "/" + std::to_string(i) + "/resource_param";
                    if (params_used_outside_resource_param.count(*p.resource_param)) {
                        addError("V-PROF-4", item.file, rpPtr,
                                 "port-bound parameter '" + *p.resource_param +
                                     "' cannot be used outside a recipe port's resource_param");
                        ok = false;
                    }
                    if (!p.res.has_value()) {
                        const ParameterDef* pdef = m_pkg.findParameter(*p.resource_param);
                        if (pdef != nullptr &&
                            (pdef->visible_if.compiled_expr.references_port_base_resource ||
                             pdef->allowed_if.compiled_expr.references_port_base_resource)) {
                            addError("V-EXPR-3", item.file, rpPtr,
                                     "'port.base_resource' used by parameter '" + *p.resource_param +
                                         "' requires static 'res' on recipe port");
                            ok = false;
                        }
                    }
                }
            };
            validateRecipeResourceParamPorts(rec.in, "in");
            validateRecipeResourceParamPorts(rec.out, "out");
        }

        if (rec.in.empty() && rec.out.empty() && cascade_root.empty()) {
            if ((j_in == nullptr || (j_in->is_array() && j_in->empty())) &&
                (j_out == nullptr || (j_out->is_array() && j_out->empty()))) {
                addError("V-NUM-4", item.file, item.json_pointer,
                         "recipe has no inputs and no outputs");
                ok = false;
            }
        }

        // Parse overrides structure (V-OVR-1)
        if (j_overrides != nullptr) {
            const json& ovj = *j_overrides;
            std::string ov_ptr = item.json_pointer + "/overrides";
            if (!ovj.is_object()) {
                addError("V-STRUCT-2", item.file, ov_ptr,
                         "expected object for 'overrides', got " + jsonTypeName(ovj));
                ok = false;
            } else {
                rec.overrides.has_any = true;
                for (auto it = ovj.begin(); it != ovj.end(); ++it) {
                    const std::string& k = it.key();
                    if (std::find(kOverrideKeys.begin(), kOverrideKeys.end(), k) ==
                        kOverrideKeys.end()) {
                        addError("V-OVR-1", item.file, ov_ptr + "/" + k,
                                 "'" + k + "' cannot be overridden per recipe");
                        ok = false;
                    }
                }

                auto readStrOvr = [&](const char* f, std::optional<std::string>& out_s) {
                    if (!ovj.contains(f)) return;
                    if (!ovj[f].is_string()) {
                        addError("V-STRUCT-2", item.file, ov_ptr + "/" + f,
                                 std::string("expected string for 'overrides.") + f + "', got " +
                                     jsonTypeName(ovj[f]));
                        ok = false;
                    } else {
                        out_s = ovj[f].get<std::string>();
                    }
                };
                readStrOvr("craft_time", rec.overrides.craft_time);
                readStrOvr("input_amount", rec.overrides.input_amount);
                readStrOvr("output_amount", rec.overrides.output_amount);

                auto readBoolOvr = [&](const char* f, BoolOrExpr& out_be) {
                    if (!ovj.contains(f)) return;
                    const json& fj = ovj[f];
                    if (fj.is_boolean()) {
                        out_be.is_present = true;
                        out_be.is_literal = true;
                        out_be.literal_value = fj.get<bool>();
                    } else if (fj.is_string()) {
                        out_be.is_present = true;
                        out_be.is_literal = false;
                        out_be.expr_src = fj.get<std::string>();
                    } else {
                        addError("V-STRUCT-2", item.file, ov_ptr + "/" + f,
                                 std::string("expected bool or string for 'overrides.") + f +
                                     "', got " + jsonTypeName(fj));
                        ok = false;
                    }
                };
                readBoolOvr("port_enabled", rec.overrides.port_enabled);
                readBoolOvr("input_enabled", rec.overrides.input_enabled);
                readBoolOvr("output_enabled", rec.overrides.output_enabled);

                if (ovj.contains("let")) {
                    if (!ovj["let"].is_object()) {
                        addError("V-STRUCT-2", item.file, ov_ptr + "/let",
                                 "expected object for 'overrides.let', got " + jsonTypeName(ovj["let"]));
                        ok = false;
                    } else {
                        for (auto it = ovj["let"].begin(); it != ovj["let"].end(); ++it) {
                            const std::string& lname = it.key();
                            if (lname == "notes" && it.value().is_string()) continue;
                            if (!it.value().is_string()) {
                                addError("V-STRUCT-2", item.file, ov_ptr + "/let/" + lname,
                                         "expected expression string for override let '" + lname + "'");
                                ok = false;
                            } else {
                                rec.overrides.let[lname] = it.value().get<std::string>();
                            }
                        }
                    }
                }

                if (ovj.contains("requires")) {
                    if (!ovj["requires"].is_array()) {
                        addError("V-STRUCT-2", item.file, ov_ptr + "/requires",
                                 "expected array for 'overrides.requires'");
                        ok = false;
                    } else {
                        for (size_t ri = 0; ri < ovj["requires"].size(); ++ri) {
                            const json& req_j = ovj["requires"][ri];
                            std::string rptr = ov_ptr + "/requires/" + std::to_string(ri);
                            if (!req_j.is_object() ||
                                !checkAllowedKeys(req_j, item.file, rptr, kRequireKeys) ||
                                !req_j.contains("expr") || !req_j["expr"].is_string() ||
                                !req_j.contains("message") || !req_j["message"].is_string()) {
                                addError("V-STRUCT-2", item.file, rptr,
                                         "override requirement must have string 'expr' and 'message'");
                                ok = false;
                                continue;
                            }
                            RequireRule rr;
                            rr.expr_src = req_j["expr"].get<std::string>();
                            rr.message = req_j["message"].get<std::string>();
                            rec.overrides.requires_rules.push_back(std::move(rr));
                        }
                    }
                }

                if (ovj.contains("metrics")) {
                    if (!ovj["metrics"].is_object()) {
                        addError("V-STRUCT-2", item.file, ov_ptr + "/metrics",
                                 "expected object for 'overrides.metrics'");
                        ok = false;
                    } else {
                        for (auto it = ovj["metrics"].begin(); it != ovj["metrics"].end(); ++it) {
                            const std::string& mid = it.key();
                            if (mid == "notes" && it.value().is_string()) continue;
                            std::string mptr = ov_ptr + "/metrics/" + mid;
                            if (m_failedMetrics.count(mid)) {
                                continue;
                            }
                            if (m_pkg.findMetric(mid) == nullptr) {
                                addError("V-PROF-3", item.file, mptr,
                                         "unknown metric '" + mid + "' in recipe overrides");
                                ok = false;
                                continue;
                            }
                            const json& mej = it.value();
                            if (!mej.is_object()) {
                                addError("V-STRUCT-2", item.file, mptr,
                                         "expected object for metric override");
                                ok = false;
                                continue;
                            }
                            if (!checkAllowedKeys(mej, item.file, mptr, kMetricEntryKeys)) {
                                ok = false;
                            }
                            int fcount = 0;
                            if (mej.contains("per_machine")) ++fcount;
                            if (mej.contains("per_craft")) ++fcount;
                            if (mej.contains("value")) ++fcount;
                            if (fcount != 1) {
                                addError("V-PROF-3", item.file, mptr,
                                         "give exactly one of per_machine, per_craft, value");
                                ok = false;
                                continue;
                            }
                            ProfileMetricEntry pme;
                            pme.metric_id = mid;
                            pme.enabled.is_present = true;
                            pme.enabled.is_literal = true;
                            pme.enabled.literal_value = true;
                            if (mej.contains("enabled")) {
                                if (mej["enabled"].is_boolean()) {
                                    pme.enabled.is_literal = true;
                                    pme.enabled.literal_value = mej["enabled"].get<bool>();
                                } else if (mej["enabled"].is_string()) {
                                    pme.enabled.is_literal = false;
                                    pme.enabled.expr_src = mej["enabled"].get<std::string>();
                                } else {
                                    addError("V-STRUCT-2", item.file, mptr + "/enabled",
                                             "expected bool or string for 'enabled'");
                                    ok = false;
                                }
                            }
                            const char* fk = mej.contains("per_machine")
                                ? "per_machine"
                                : (mej.contains("per_craft") ? "per_craft" : "value");
                            pme.form = mej.contains("per_machine")
                                ? MetricFormKind::PerMachine
                                : (mej.contains("per_craft") ? MetricFormKind::PerCraft : MetricFormKind::Value);
                            if (mej[fk].is_number()) {
                                double d = mej[fk].get<double>();
                                if (!std::isfinite(d)) {
                                    addError("V-NUM-1", item.file, mptr + "/" + fk,
                                             "metric override value must be finite");
                                    ok = false;
                                    continue;
                                }
                                pme.expr_src = formatDoubleLiteral(d);
                            } else if (mej[fk].is_string()) {
                                pme.expr_src = mej[fk].get<std::string>();
                            } else {
                                addError("V-STRUCT-2", item.file, mptr + "/" + fk,
                                         "expected expression string for metric override");
                                ok = false;
                                continue;
                            }
                            m_usedMetrics.insert(mid);
                            rec.overrides.metric_order.push_back(mid);
                            rec.overrides.metrics[mid] = std::move(pme);
                        }
                    }
                }
            }
        }

        if (j_visible_if != nullptr) {
            if (!parseAndCompileVisibilityField(
                    rj, "visible_if", expr::ExprContext::RecipeVisibility,
                    base_env, item.file, item.json_pointer, rec.visible_if, cascade_root)) {
                ok = false;
            }
        }

        // Compile overrides and port formulas against each unique compatible profile (§2.9 item 2).
        // Pure-data recipes (no overrides, all static-res ports with no port expressions/params)
        // skip per-profile CompiledRecipeProfile allocation; NodeEvaluator uses an empty default.
        if (ok && cascade_root.empty() && (rec.overrides.has_any || has_dynamic_or_expr_ports)) {
            for (const std::string& prof_id : rec.compatible_profile_ids) {
                const Profile* prof_ptr = m_pkg.findProfile(prof_id);
                if (prof_ptr == nullptr) continue;

                std::string rep_mach = rec.compatible_machine_ids.empty()
                    ? ""
                    : rec.compatible_machine_ids.front();
                for (const std::string& mid : rec.compatible_machine_ids) {
                    const Machine* m = m_pkg.findMachine(mid);
                    if (m != nullptr && m->profile == prof_id) {
                        rep_mach = mid;
                        break;
                    }
                }

                CompiledRecipeProfile crp;
                if (!validateAndCompileRecipeForProfile(
                        rec, *prof_ptr, rep_mach, item.file, item.json_pointer,
                        base_env, seen_resource_params_on_recipe, crp,
                        recipe_formula_params, cascade_root)) {
                    ok = false;
                    if (!cascade_root.empty()) break;
                } else {
                    rec.compiled_by_profile.emplace(prof_id, std::move(crp));
                }
            }
        }

        if (ok && cascade_root.empty() && !rec.id.empty()) {
            for (const std::string& rp : seen_resource_params_on_recipe) {
                params_used_as_recipe_port_param.insert(rp);
                auto pit = m_pkg.parameter_index.find(rp);
                if (pit != m_pkg.parameter_index.end()) {
                    m_pkg.parameters[pit->second].is_port_bound = true;
                }
            }
            for (const std::string& fp : recipe_formula_params) {
                params_used_outside_resource_param.insert(fp);
            }
            if (rec.visible_if.is_present) {
                m_pkg.has_entity_visibility = true;
            }
            if (item.file != last_recipe_file) {
                last_recipe_file = item.file;
                auto fit = m_loadedFileIndex.find(item.file);
                last_recipe_file_idx = (fit != m_loadedFileIndex.end())
                    ? fit->second
                    : static_cast<size_t>(-1);
            }
            if (last_recipe_file_idx != static_cast<size_t>(-1)) {
                ++m_report.loaded_files[last_recipe_file_idx].recipes;
            }
            m_pkg.recipe_index[rec.id] = m_pkg.recipes.size();
            m_pkg.recipes.push_back(std::move(rec));
        } else if (!id.empty()) {
            if (!cascade_root.empty() && m_report.errors.size() == errors_before) {
                recordCascadeDrop("recipe", id, cascade_root);
            }
            m_failedRecipes.insert(id);
            markDropped("recipes", id);
        }
    }
}


} // namespace gamedata::loader_detail
