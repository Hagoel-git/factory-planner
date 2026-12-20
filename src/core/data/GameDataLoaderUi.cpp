#include "core/data/GameDataLoaderInternal.h"

#include <algorithm>
#include <array>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace gamedata::loader_detail {

// ========================================================================
// Stage 8b: Recipe Picker UI Configuration (ADD-3 §4, V-UI-4)
// ========================================================================

void PackageLoader::runStage8bRecipePicker() {
    if (m_rawRecipePickers.empty()) {
        return;
    }

    m_pkg.recipe_picker.is_present = true;

    static const std::vector<std::string> kPickerKeys = {
        "filters", "notes", "row_meta", "sorts", "tabs"
    };
    static const std::vector<std::string> kTabsKeys = {
        "by", "custom", "notes"
    };
    static const std::vector<std::string> kCustomTabKeys = {
        "icon_machine", "id", "label", "match", "notes"
    };
    static const std::vector<std::string> kFilterKeys = {
        "allow_none", "id", "label", "match", "notes", "option_set", "type", "unit"
    };
    static const std::vector<std::string> kRowMetaKeys = {
        "expr", "format", "label", "notes", "visible_if"
    };
    static const std::vector<std::string> kSortKeys = {
        "expr", "id", "label", "notes"
    };

    expr::CompileEnv base_env = buildBaseCompileEnv();
    base_env.context = expr::ExprContext::RecipePickerFilter;
    base_env.check_profile_params = false;
    base_env.profile_params.clear();
    base_env.let_types.clear();
    base_env.allow_option = false;
    base_env.allow_port_in_static = false;
    base_env.port_has_base_resource = false;

    auto compilePickerExpr = [&](const std::string& src,
                                 expr::ExpectedType expected_t,
                                 const std::string& file,
                                 const std::string& ptr,
                                 const std::optional<std::string>& option_set_id,
                                 bool require_scalar_display,
                                 expr::CompiledExpr& out_compiled) -> bool {
        expr::CompileEnv env = base_env;
        if (option_set_id.has_value()) {
            env.allow_option = true;
            env.option_type = expr::ExprType::option(*option_set_id);
        }
        expr::CompileResult res = expr::compile(src, env, expected_t);
        if (!res.ok) {
            if (findSecondaryCompileCause(res.error).has_value()) {
                return false;
            }
            std::string rule =
                (res.error.rule_id == "V-EXPR-3" || res.error.rule_id == "V-EXPR-4")
                    ? "V-UI-4"
                    : res.error.rule_id;
            addCompileError(res.error, file, ptr, rule);
            return false;
        }
        if (findFailedEntityCause(res.expr).has_value()) {
            return false;
        }
        if (require_scalar_display && !isDisplayableScalarType(res.expr.type)) {
            addError("V-UI-4", file, ptr,
                     "recipe_picker.row_meta expr must evaluate to number, bool, or string, got " +
                         res.expr.type.toString());
            return false;
        }
        recordExprUsage(res.expr);
        out_compiled = std::move(res.expr);
        return true;
    };

    bool seen_tabs = false;
    std::string first_tabs_loc;
    std::unordered_set<std::string> seen_custom_tab_ids;
    std::unordered_set<std::string> seen_filter_ids;
    std::unordered_set<std::string> seen_sort_ids;

    for (const RawEntry& raw : m_rawRecipePickers) {
        EntityScope entity_scope(m_currentEntity, "recipe_picker");
        const json& rpj = raw.value;
        checkAllowedKeys(rpj, raw.file, raw.json_pointer, kPickerKeys);
        if (rpj.contains("notes") && rpj["notes"].is_string() && m_pkg.recipe_picker.notes.empty()) {
            m_pkg.recipe_picker.notes = rpj["notes"].get<std::string>();
        }

        // 1. tabs
        if (rpj.contains("tabs")) {
            const std::string tptr = raw.json_pointer + "/tabs";
            const json& tj = rpj["tabs"];
            if (seen_tabs) {
                addError("V-ID-2", raw.file, tptr,
                         "duplicate 'recipe_picker.tabs' (first defined at " + first_tabs_loc + ")");
                markDropped("recipe_picker", "tabs");
            } else {
                seen_tabs = true;
                first_tabs_loc = raw.file + ": " + tptr;
                if (!tj.is_object()) {
                    addError("V-STRUCT-2", raw.file, tptr,
                             "expected object for 'recipe_picker.tabs', got " + jsonTypeName(tj));
                    markDropped("recipe_picker", "tabs");
                } else {
                    bool tabs_ok = checkAllowedKeys(tj, raw.file, tptr, kTabsKeys);
                    const bool has_by = tj.contains("by");
                    const bool has_custom = tj.contains("custom");
                    if (has_by == has_custom) {
                        addError("V-UI-4", raw.file, tptr,
                                 "recipe_picker.tabs must specify exactly one of 'by' or 'custom'");
                        tabs_ok = false;
                    }
                    RecipePickerTabsDef tabs_def;
                    tabs_def.is_explicit = true;
                    if (tj.contains("notes") && tj["notes"].is_string()) {
                        tabs_def.notes = tj["notes"].get<std::string>();
                    }

                    if (has_by && !has_custom) {
                        if (!tj["by"].is_string()) {
                            addError("V-STRUCT-2", raw.file, tptr + "/by",
                                     "expected string for 'by', got " + jsonTypeName(tj["by"]));
                            tabs_ok = false;
                        } else {
                            std::string by_str = tj["by"].get<std::string>();
                            if (by_str == "machine") {
                                tabs_def.mode = RecipePickerTabMode::ByMachine;
                            } else if (by_str == "category") {
                                tabs_def.mode = RecipePickerTabMode::ByCategory;
                            } else {
                                addError("V-UI-4", raw.file, tptr + "/by",
                                         "invalid recipe_picker.tabs.by '" + by_str +
                                             "' (expected 'machine' or 'category')",
                                         0, 0, by_str);
                                tabs_ok = false;
                            }
                        }
                    } else if (has_custom && !has_by) {
                        tabs_def.mode = RecipePickerTabMode::Custom;
                        const json& carr = tj["custom"];
                        if (!carr.is_array()) {
                            addError("V-STRUCT-2", raw.file, tptr + "/custom",
                                     "expected array for 'custom', got " + jsonTypeName(carr));
                            tabs_ok = false;
                        } else if (carr.empty()) {
                            addError("V-UI-4", raw.file, tptr + "/custom",
                                     "recipe_picker.tabs.custom must contain at least one tab");
                            tabs_ok = false;
                        } else {
                            for (size_t i = 0; i < carr.size(); ++i) {
                                const json& cj = carr[i];
                                const std::string cptr = tptr + "/custom/" + std::to_string(i);
                                if (!cj.is_object()) {
                                    addError("V-STRUCT-2", raw.file, cptr,
                                             "expected object for custom tab, got " + jsonTypeName(cj));
                                    tabs_ok = false;
                                    continue;
                                }
                                bool tab_ok = checkAllowedKeys(cj, raw.file, cptr, kCustomTabKeys);
                                RecipePickerCustomTab ctab;
                                if (cj.contains("notes") && cj["notes"].is_string()) {
                                    ctab.notes = cj["notes"].get<std::string>();
                                }
                                if (!cj.contains("id")) {
                                    addError("V-UI-4", raw.file, cptr + "/id", "custom tab requires 'id'");
                                    tab_ok = false;
                                } else if (!cj["id"].is_string()) {
                                    addError("V-STRUCT-2", raw.file, cptr + "/id",
                                             "expected string for 'id', got " + jsonTypeName(cj["id"]));
                                    tab_ok = false;
                                } else {
                                    ctab.id = cj["id"].get<std::string>();
                                    if (!expr::isValidSlugId(ctab.id)) {
                                        addError("V-ID-1", raw.file, cptr + "/id",
                                                 "invalid custom tab id '" + ctab.id +
                                                     "' (must match [a-z0-9_-]+)",
                                                 0, 0, ctab.id);
                                        tab_ok = false;
                                    } else if (!seen_custom_tab_ids.insert(ctab.id).second) {
                                        addError("V-UI-4", raw.file, cptr + "/id",
                                                 "duplicate custom tab id '" + ctab.id + "'",
                                                 0, 0, ctab.id);
                                        tab_ok = false;
                                    }
                                }
                                ctab.label = ctab.id;
                                if (cj.contains("label")) {
                                    if (!cj["label"].is_string()) {
                                        addError("V-STRUCT-2", raw.file, cptr + "/label",
                                                 "expected string for 'label', got " + jsonTypeName(cj["label"]));
                                        tab_ok = false;
                                    } else {
                                        ctab.label = cj["label"].get<std::string>();
                                    }
                                }
                                if (cj.contains("icon_machine")) {
                                    if (!cj["icon_machine"].is_string()) {
                                        addError("V-STRUCT-2", raw.file, cptr + "/icon_machine",
                                                 "expected string for 'icon_machine', got " +
                                                     jsonTypeName(cj["icon_machine"]));
                                        tab_ok = false;
                                    } else {
                                        std::string mid = cj["icon_machine"].get<std::string>();
                                        if (m_failedMachines.count(mid)) {
                                            tab_ok = false;
                                        } else if (m_pkg.findMachine(mid) == nullptr) {
                                            std::vector<std::string> mcands;
                                            for (const auto& m : m_pkg.machines) mcands.push_back(m.id);
                                            std::string msg = "unknown machine '" + mid +
                                                              "' in recipe_picker.tabs.custom";
                                            if (auto sug = expr::findBestSuggestion(mid, mcands, &m_suggestionBudget)) {
                                                msg += " (did you mean '" + *sug + "'?)";
                                            }
                                            addError("V-UI-4", raw.file, cptr + "/icon_machine",
                                                     std::move(msg), 0, 0, mid);
                                            tab_ok = false;
                                        } else {
                                            ctab.icon_machine = std::move(mid);
                                        }
                                    }
                                }
                                if (!cj.contains("match")) {
                                    addError("V-UI-4", raw.file, cptr + "/match", "custom tab requires 'match'");
                                    tab_ok = false;
                                } else if (cj["match"].is_boolean()) {
                                    ctab.match_expr_src = cj["match"].get<bool>() ? "true" : "false";
                                    if (!compilePickerExpr(
                                            ctab.match_expr_src, expr::ExpectedType::Bool,
                                            raw.file, cptr + "/match", std::nullopt, false,
                                            ctab.compiled_match)) {
                                        tab_ok = false;
                                    }
                                } else if (!cj["match"].is_string()) {
                                    addError("V-STRUCT-2", raw.file, cptr + "/match",
                                             "expected bool or expression string for 'match', got " +
                                                 jsonTypeName(cj["match"]));
                                    tab_ok = false;
                                } else {
                                    ctab.match_expr_src = cj["match"].get<std::string>();
                                    if (!compilePickerExpr(
                                            ctab.match_expr_src, expr::ExpectedType::Bool,
                                            raw.file, cptr + "/match", std::nullopt, false,
                                            ctab.compiled_match)) {
                                        tab_ok = false;
                                    }
                                }

                                if (tab_ok) {
                                    tabs_def.custom_tabs.push_back(std::move(ctab));
                                } else {
                                    markDropped("recipe_picker", ctab.id.empty() ? ("tab:" + std::to_string(i)) : ("tab:" + ctab.id));
                                }
                            }
                        }
                    }

                    if (tabs_ok) {
                        m_pkg.recipe_picker.tabs = std::move(tabs_def);
                    } else {
                        markDropped("recipe_picker", "tabs");
                    }
                }
            }
        }

        // 2. filters
        if (rpj.contains("filters")) {
            const std::string fptr = raw.json_pointer + "/filters";
            const json& farr = rpj["filters"];
            if (!farr.is_array()) {
                addError("V-STRUCT-2", raw.file, fptr,
                         "expected array for 'recipe_picker.filters', got " + jsonTypeName(farr));
            } else {
                for (size_t i = 0; i < farr.size(); ++i) {
                    const json& fj = farr[i];
                    const std::string eptr = fptr + "/" + std::to_string(i);
                    if (!fj.is_object()) {
                        addError("V-STRUCT-2", raw.file, eptr,
                                 "expected object for filter, got " + jsonTypeName(fj));
                        continue;
                    }
                    bool fok = checkAllowedKeys(fj, raw.file, eptr, kFilterKeys);
                    RecipePickerFilterDef fdef;
                    if (fj.contains("notes") && fj["notes"].is_string()) {
                        fdef.notes = fj["notes"].get<std::string>();
                    }

                    if (!fj.contains("id")) {
                        addError("V-UI-4", raw.file, eptr + "/id", "recipe_picker filter requires 'id'");
                        fok = false;
                    } else if (!fj["id"].is_string()) {
                        addError("V-STRUCT-2", raw.file, eptr + "/id",
                                 "expected string for 'id', got " + jsonTypeName(fj["id"]));
                        fok = false;
                    } else {
                        fdef.id = fj["id"].get<std::string>();
                        if (!expr::isValidSlugId(fdef.id)) {
                            addError("V-ID-1", raw.file, eptr + "/id",
                                     "invalid filter id '" + fdef.id + "' (must match [a-z0-9_-]+)",
                                     0, 0, fdef.id);
                            fok = false;
                        } else if (!seen_filter_ids.insert(fdef.id).second) {
                            addError("V-UI-4", raw.file, eptr + "/id",
                                     "duplicate recipe_picker filter id '" + fdef.id + "'",
                                     0, 0, fdef.id);
                            fok = false;
                        }
                    }

                    fdef.label = fdef.id;
                    if (fj.contains("label")) {
                        if (!fj["label"].is_string()) {
                            addError("V-STRUCT-2", raw.file, eptr + "/label",
                                     "expected string for 'label', got " + jsonTypeName(fj["label"]));
                            fok = false;
                        } else {
                            fdef.label = fj["label"].get<std::string>();
                        }
                    }

                    bool valid_type = false;
                    if (!fj.contains("type")) {
                        addError("V-UI-4", raw.file, eptr + "/type", "recipe_picker filter requires 'type'");
                        fok = false;
                    } else if (!fj["type"].is_string()) {
                        addError("V-STRUCT-2", raw.file, eptr + "/type",
                                 "expected string for 'type', got " + jsonTypeName(fj["type"]));
                        fok = false;
                    } else {
                        std::string tstr = fj["type"].get<std::string>();
                        if (tstr == "enum") {
                            fdef.type = RecipePickerFilterType::Enum;
                            valid_type = true;
                        } else if (tstr == "tristate") {
                            fdef.type = RecipePickerFilterType::Tristate;
                            valid_type = true;
                        } else if (tstr == "range") {
                            fdef.type = RecipePickerFilterType::Range;
                            valid_type = true;
                        } else {
                            addError("V-UI-4", raw.file, eptr + "/type",
                                     "invalid filter type '" + tstr +
                                         "' (expected 'enum', 'tristate', or 'range')",
                                     0, 0, tstr);
                            fok = false;
                        }
                    }

                    if (valid_type) {
                        if (fdef.type == RecipePickerFilterType::Enum) {
                            if (fj.contains("unit")) {
                                addError("V-UI-4", raw.file, eptr + "/unit",
                                         "'unit' is only valid on 'range' filters");
                                fok = false;
                            }
                            if (fj.contains("allow_none")) {
                                if (!fj["allow_none"].is_boolean()) {
                                    addError("V-STRUCT-2", raw.file, eptr + "/allow_none",
                                             "expected bool for 'allow_none', got " +
                                                 jsonTypeName(fj["allow_none"]));
                                    fok = false;
                                } else {
                                    fdef.allow_none = fj["allow_none"].get<bool>();
                                }
                            }
                            bool has_valid_oset = false;
                            if (!fj.contains("option_set")) {
                                addError("V-UI-4", raw.file, eptr + "/option_set",
                                         "enum filter requires 'option_set'");
                                fok = false;
                            } else if (!fj["option_set"].is_string()) {
                                addError("V-STRUCT-2", raw.file, eptr + "/option_set",
                                         "expected string for 'option_set', got " +
                                             jsonTypeName(fj["option_set"]));
                                fok = false;
                            } else {
                                fdef.option_set = fj["option_set"].get<std::string>();
                                if (m_failedOptionSets.count(fdef.option_set)) {
                                    fok = false;
                                } else if (m_pkg.findOptionSet(fdef.option_set) == nullptr) {
                                    std::vector<std::string> ocands;
                                    for (const auto& os : m_pkg.option_sets) ocands.push_back(os.id);
                                    std::string msg = "unknown option_set '" + fdef.option_set +
                                                      "' in recipe_picker filter";
                                    if (auto sug = expr::findBestSuggestion(fdef.option_set, ocands, &m_suggestionBudget)) {
                                        msg += " (did you mean '" + *sug + "'?)";
                                    }
                                    addError("V-UI-4", raw.file, eptr + "/option_set",
                                             std::move(msg), 0, 0, fdef.option_set);
                                    fok = false;
                                } else {
                                    has_valid_oset = true;
                                    m_usedOptionSets.insert(fdef.option_set);
                                }
                            }
                            if (!fj.contains("match")) {
                                addError("V-UI-4", raw.file, eptr + "/match",
                                         "recipe_picker filter requires 'match'");
                                fok = false;
                            } else if (!fj["match"].is_string()) {
                                addError("V-STRUCT-2", raw.file, eptr + "/match",
                                         "expected expression string for 'match', got " +
                                             jsonTypeName(fj["match"]));
                                fok = false;
                            } else if (has_valid_oset) {
                                fdef.match_expr_src = fj["match"].get<std::string>();
                                if (!compilePickerExpr(
                                        fdef.match_expr_src, expr::ExpectedType::Bool,
                                        raw.file, eptr + "/match", fdef.option_set, false,
                                        fdef.compiled_match)) {
                                    fok = false;
                                }
                            }
                        } else if (fdef.type == RecipePickerFilterType::Tristate) {
                            if (fj.contains("option_set")) {
                                addError("V-UI-4", raw.file, eptr + "/option_set",
                                         "'option_set' is only valid on 'enum' filters");
                                fok = false;
                            }
                            if (fj.contains("allow_none")) {
                                addError("V-UI-4", raw.file, eptr + "/allow_none",
                                         "'allow_none' is only valid on 'enum' filters");
                                fok = false;
                            }
                            if (fj.contains("unit")) {
                                addError("V-UI-4", raw.file, eptr + "/unit",
                                         "'unit' is only valid on 'range' filters");
                                fok = false;
                            }
                            if (!fj.contains("match")) {
                                addError("V-UI-4", raw.file, eptr + "/match",
                                         "recipe_picker filter requires 'match'");
                                fok = false;
                            } else if (fj["match"].is_boolean()) {
                                fdef.match_expr_src = fj["match"].get<bool>() ? "true" : "false";
                                if (!compilePickerExpr(
                                        fdef.match_expr_src, expr::ExpectedType::Bool,
                                        raw.file, eptr + "/match", std::nullopt, false,
                                        fdef.compiled_match)) {
                                    fok = false;
                                }
                            } else if (!fj["match"].is_string()) {
                                addError("V-STRUCT-2", raw.file, eptr + "/match",
                                         "expected bool or expression string for 'match', got " +
                                             jsonTypeName(fj["match"]));
                                fok = false;
                            } else {
                                fdef.match_expr_src = fj["match"].get<std::string>();
                                if (!compilePickerExpr(
                                        fdef.match_expr_src, expr::ExpectedType::Bool,
                                        raw.file, eptr + "/match", std::nullopt, false,
                                        fdef.compiled_match)) {
                                    fok = false;
                                }
                            }
                        } else { // Range
                            if (fj.contains("option_set")) {
                                addError("V-UI-4", raw.file, eptr + "/option_set",
                                         "'option_set' is only valid on 'enum' filters");
                                fok = false;
                            }
                            if (fj.contains("allow_none")) {
                                addError("V-UI-4", raw.file, eptr + "/allow_none",
                                         "'allow_none' is only valid on 'enum' filters");
                                fok = false;
                            }
                            if (fj.contains("unit")) {
                                if (!fj["unit"].is_string()) {
                                    addError("V-STRUCT-2", raw.file, eptr + "/unit",
                                             "expected string for 'unit', got " + jsonTypeName(fj["unit"]));
                                    fok = false;
                                } else {
                                    fdef.unit = fj["unit"].get<std::string>();
                                }
                            }
                            if (!fj.contains("match")) {
                                addError("V-UI-4", raw.file, eptr + "/match",
                                         "recipe_picker range filter requires numeric 'match' expression");
                                fok = false;
                            } else if (!fj["match"].is_string()) {
                                addError("V-STRUCT-2", raw.file, eptr + "/match",
                                         "expected expression string for 'match', got " +
                                             jsonTypeName(fj["match"]));
                                fok = false;
                            } else {
                                fdef.match_expr_src = fj["match"].get<std::string>();
                                if (!compilePickerExpr(
                                        fdef.match_expr_src, expr::ExpectedType::Number,
                                        raw.file, eptr + "/match", std::nullopt, false,
                                        fdef.compiled_match)) {
                                    fok = false;
                                }
                            }
                        }
                    }

                    if (fok) {
                        m_pkg.recipe_picker.filters.push_back(std::move(fdef));
                    } else {
                        markDropped("recipe_picker",
                                    fdef.id.empty() ? ("filter:" + std::to_string(i)) : ("filter:" + fdef.id));
                    }
                }
            }
        }

        // 3. row_meta
        if (rpj.contains("row_meta")) {
            const std::string mptr = raw.json_pointer + "/row_meta";
            const json& marr = rpj["row_meta"];
            if (!marr.is_array()) {
                addError("V-STRUCT-2", raw.file, mptr,
                         "expected array for 'recipe_picker.row_meta', got " + jsonTypeName(marr));
            } else {
                for (size_t i = 0; i < marr.size(); ++i) {
                    const json& mj = marr[i];
                    const std::string eptr = mptr + "/" + std::to_string(i);
                    if (!mj.is_object()) {
                        addError("V-STRUCT-2", raw.file, eptr,
                                 "expected object for row_meta entry, got " + jsonTypeName(mj));
                        continue;
                    }
                    bool mok = checkAllowedKeys(mj, raw.file, eptr, kRowMetaKeys);
                    RecipePickerRowMetaDef mdef;
                    if (mj.contains("notes") && mj["notes"].is_string()) {
                        mdef.notes = mj["notes"].get<std::string>();
                    }
                    if (mj.contains("label")) {
                        if (!mj["label"].is_string()) {
                            addError("V-STRUCT-2", raw.file, eptr + "/label",
                                     "expected string for 'label', got " + jsonTypeName(mj["label"]));
                            mok = false;
                        } else {
                            mdef.label = mj["label"].get<std::string>();
                        }
                    }
                    if (mj.contains("format")) {
                        if (!mj["format"].is_string()) {
                            addError("V-STRUCT-2", raw.file, eptr + "/format",
                                     "expected string for 'format', got " + jsonTypeName(mj["format"]));
                            mok = false;
                        } else {
                            mdef.format = mj["format"].get<std::string>();
                        }
                    }
                    if (!mj.contains("expr")) {
                        addError("V-UI-4", raw.file, eptr + "/expr",
                                 "recipe_picker row_meta entry requires 'expr'");
                        mok = false;
                    } else if (!mj["expr"].is_string()) {
                        addError("V-STRUCT-2", raw.file, eptr + "/expr",
                                 "expected expression string for 'expr', got " + jsonTypeName(mj["expr"]));
                        mok = false;
                    } else {
                        mdef.expr_src = mj["expr"].get<std::string>();
                        if (!compilePickerExpr(
                                mdef.expr_src, expr::ExpectedType::Any,
                                raw.file, eptr + "/expr", std::nullopt, true,
                                mdef.compiled_expr)) {
                            mok = false;
                        }
                    }
                    if (mj.contains("visible_if")) {
                        const json& vj = mj["visible_if"];
                        if (vj.is_boolean()) {
                            mdef.visible_if.is_present = true;
                            mdef.visible_if.is_literal = true;
                            mdef.visible_if.literal_value = vj.get<bool>();
                            mdef.visible_if.expr_src = mdef.visible_if.literal_value ? "true" : "false";
                        } else if (!vj.is_string()) {
                            addError("V-STRUCT-2", raw.file, eptr + "/visible_if",
                                     "expected bool or expression string for 'visible_if', got " +
                                         jsonTypeName(vj));
                            mok = false;
                        } else {
                            mdef.visible_if.is_present = true;
                            mdef.visible_if.is_literal = false;
                            mdef.visible_if.expr_src = vj.get<std::string>();
                            if (!compilePickerExpr(
                                    mdef.visible_if.expr_src, expr::ExpectedType::Bool,
                                    raw.file, eptr + "/visible_if", std::nullopt, false,
                                    mdef.visible_if.compiled_expr)) {
                                mok = false;
                            }
                        }
                    }

                    if (mok) {
                        m_pkg.recipe_picker.row_meta.push_back(std::move(mdef));
                    } else {
                        markDropped("recipe_picker", "row_meta:" + std::to_string(i));
                    }
                }
            }
        }

        // 4. sorts
        if (rpj.contains("sorts")) {
            const std::string sptr = raw.json_pointer + "/sorts";
            const json& sarr = rpj["sorts"];
            if (!sarr.is_array()) {
                addError("V-STRUCT-2", raw.file, sptr,
                         "expected array for 'recipe_picker.sorts', got " + jsonTypeName(sarr));
            } else {
                for (size_t i = 0; i < sarr.size(); ++i) {
                    const json& sj = sarr[i];
                    const std::string eptr = sptr + "/" + std::to_string(i);
                    if (!sj.is_object()) {
                        addError("V-STRUCT-2", raw.file, eptr,
                                 "expected object for sort entry, got " + jsonTypeName(sj));
                        continue;
                    }
                    bool sok = checkAllowedKeys(sj, raw.file, eptr, kSortKeys);
                    RecipePickerSortDef sdef;
                    if (sj.contains("notes") && sj["notes"].is_string()) {
                        sdef.notes = sj["notes"].get<std::string>();
                    }
                    if (!sj.contains("id")) {
                        addError("V-UI-4", raw.file, eptr + "/id",
                                 "recipe_picker sort entry requires 'id'");
                        sok = false;
                    } else if (!sj["id"].is_string()) {
                        addError("V-STRUCT-2", raw.file, eptr + "/id",
                                 "expected string for 'id', got " + jsonTypeName(sj["id"]));
                        sok = false;
                    } else {
                        sdef.id = sj["id"].get<std::string>();
                        if (!expr::isValidSlugId(sdef.id)) {
                            addError("V-ID-1", raw.file, eptr + "/id",
                                     "invalid sort id '" + sdef.id + "' (must match [a-z0-9_-]+)",
                                     0, 0, sdef.id);
                            sok = false;
                        } else if (!seen_sort_ids.insert(sdef.id).second) {
                            addError("V-UI-4", raw.file, eptr + "/id",
                                     "duplicate recipe_picker sort id '" + sdef.id + "'",
                                     0, 0, sdef.id);
                            sok = false;
                        }
                    }
                    sdef.label = sdef.id;
                    if (sj.contains("label")) {
                        if (!sj["label"].is_string()) {
                            addError("V-STRUCT-2", raw.file, eptr + "/label",
                                     "expected string for 'label', got " + jsonTypeName(sj["label"]));
                            sok = false;
                        } else {
                            sdef.label = sj["label"].get<std::string>();
                        }
                    }
                    if (!sj.contains("expr")) {
                        addError("V-UI-4", raw.file, eptr + "/expr",
                                 "recipe_picker sort entry requires numeric 'expr'");
                        sok = false;
                    } else if (!sj["expr"].is_string()) {
                        addError("V-STRUCT-2", raw.file, eptr + "/expr",
                                 "expected expression string for 'expr', got " + jsonTypeName(sj["expr"]));
                        sok = false;
                    } else {
                        sdef.expr_src = sj["expr"].get<std::string>();
                        if (!compilePickerExpr(
                                sdef.expr_src, expr::ExpectedType::Number,
                                raw.file, eptr + "/expr", std::nullopt, false,
                                sdef.compiled_expr)) {
                            sok = false;
                        }
                    }

                    if (sok) {
                        m_pkg.recipe_picker.sorts.push_back(std::move(sdef));
                    } else {
                        markDropped("recipe_picker",
                                    sdef.id.empty() ? ("sort:" + std::to_string(i)) : ("sort:" + sdef.id));
                    }
                }
            }
        }
    }
}

// ========================================================================
// Stage 8c: totals_sections & panels UI Config (ADD-3 §5, V-UI-5)
// ========================================================================

void PackageLoader::runStage8cTotalsAndPanels() {
    if (!m_hasRawTotalsSections && m_rawPanels.empty()) {
        return;
    }

    static const std::vector<std::string> kMetricsSummaryKeys = {
        "default_open", "kind", "metrics", "notes", "title", "visible_if"
    };
    static const std::vector<std::string> kGroupBreakdownKeys = {
        "count_rounding", "default_open", "filter", "group_by", "kind",
        "notes", "row", "sort", "title", "tooltip", "visible_if"
    };
    static const std::vector<std::string> kGroupRowKeys = {
        "badge", "icon", "inline_metric", "label", "notes", "show_exact", "show_rounded"
    };
    static const std::vector<std::string> kGroupTooltipKeys = {
        "metrics", "notes", "show_nodes"
    };
    static const std::vector<std::string> kResourceBalanceKeys = {
        "default_open", "kind", "notes", "resource_kinds",
        "show_excess", "show_inputs", "show_outputs", "title", "visible_if"
    };
    static const std::vector<std::string> kGlobalsGroupKeys = {
        "default_open", "globals", "kind", "notes", "title", "visible_if"
    };
    static const std::vector<std::string> kNodeListKeys = {
        "columns", "default_open", "filter", "kind", "notes", "title", "visible_if"
    };
    static const std::vector<std::string> kPanelKeys = {
        "default_open", "id", "notes", "sections", "title", "visible_if"
    };

    expr::CompileEnv panel_env = buildBaseCompileEnv();
    panel_env.context = expr::ExprContext::PanelNodeFilter;
    panel_env.check_profile_params = false;
    panel_env.profile_params.clear();
    panel_env.let_types.clear();
    panel_env.allow_option = false;
    panel_env.allow_port_in_static = false;
    panel_env.port_has_base_resource = false;

    expr::CompileEnv panel_vis_env = buildBaseCompileEnv();
    panel_vis_env.context = expr::ExprContext::GlobalStatic;
    panel_vis_env.check_profile_params = false;
    panel_vis_env.profile_params.clear();
    panel_vis_env.let_types.clear();
    panel_vis_env.allow_option = false;
    panel_vis_env.allow_port_in_static = false;
    panel_vis_env.port_has_base_resource = false;

    auto collectMetricCandidates = [&]() {
        std::vector<std::string> cands;
        cands.reserve(m_pkg.metrics.size());
        for (const auto& m : m_pkg.metrics) cands.push_back(m.id);
        return cands;
    };
    auto collectGlobalCandidates = [&]() {
        std::vector<std::string> cands;
        cands.reserve(m_pkg.globals.size());
        for (const auto& g : m_pkg.globals) cands.push_back(g.id);
        return cands;
    };
    auto collectParamCandidates = [&]() {
        std::vector<std::string> cands;
        cands.reserve(m_pkg.parameters.size());
        for (const auto& p : m_pkg.parameters) cands.push_back(p.id);
        return cands;
    };
    auto collectResourceKindCandidates = [&]() {
        std::vector<std::string> cands;
        cands.reserve(m_pkg.resource_kinds.size());
        for (const auto& rk : m_pkg.resource_kinds) cands.push_back(rk.id);
        return cands;
    };

    auto validateAggregatableMetric = [&](const std::string& mid,
                                          const std::string& file,
                                          const std::string& ptr,
                                          const char* contextLabel) -> bool {
        if (m_failedMetrics.count(mid)) {
            return false;
        }
        const MetricDef* mdef = m_pkg.findMetric(mid);
        if (mdef == nullptr) {
            auto cands = collectMetricCandidates();
            std::string msg = "unknown metric '" + mid + "' in " + contextLabel;
            if (auto sug = expr::findBestSuggestion(mid, cands, &m_suggestionBudget)) {
                msg += " (did you mean '" + *sug + "'?)";
            }
            addError("V-UI-5", file, ptr, std::move(msg), 0, 0, mid);
            return false;
        }
        if (mdef->aggregate == MetricAggregate::None) {
            addError("V-UI-5", file, ptr,
                     "metric '" + mid + "' has aggregate 'none' and cannot be aggregated in " + contextLabel,
                     0, 0, mid);
            return false;
        }
        return true;
    };

    auto compilePanelVisibleIf = [&](const json& obj,
                                     const std::string& file,
                                     const std::string& ptr,
                                     BoolOrExpr& out_be) -> bool {
        out_be = BoolOrExpr{};
        if (!obj.contains("visible_if")) {
            return true;
        }
        const json& vj = obj["visible_if"];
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

        expr::CompileResult res = expr::compile(out_be.expr_src, panel_vis_env, expr::ExpectedType::Bool);
        if (!res.ok) {
            if (findSecondaryCompileCause(res.error).has_value()) {
                return false;
            }
            std::string rule =
                (res.error.rule_id == "V-EXPR-3" || res.error.rule_id == "V-EXPR-4")
                    ? "V-UI-5"
                    : res.error.rule_id;
            addCompileError(res.error, file, ptr, rule);
            return false;
        }
        if (findFailedEntityCause(res.expr).has_value()) {
            return false;
        }
        recordExprUsage(res.expr);
        out_be.compiled_expr = std::move(res.expr);
        return true;
    };

    auto compilePanelFilter = [&](const json& obj,
                                  const std::string& file,
                                  const std::string& ptr,
                                  BoolOrExpr& out_be) -> bool {
        out_be = BoolOrExpr{};
        if (!obj.contains("filter")) {
            return true;
        }
        const json& fj = obj["filter"];
        if (fj.is_boolean()) {
            out_be.is_present = true;
            out_be.is_literal = true;
            out_be.literal_value = fj.get<bool>();
            out_be.expr_src = out_be.literal_value ? "true" : "false";
            return true;
        }
        if (!fj.is_string()) {
            addError("V-STRUCT-2", file, ptr,
                     "expected bool or expression string for 'filter', got " + jsonTypeName(fj));
            return false;
        }
        out_be.is_present = true;
        out_be.is_literal = false;
        out_be.expr_src = fj.get<std::string>();

        expr::CompileResult res = expr::compile(out_be.expr_src, panel_env, expr::ExpectedType::Bool);
        if (!res.ok) {
            if (findSecondaryCompileCause(res.error).has_value()) {
                return false;
            }
            std::string rule =
                (res.error.rule_id == "V-EXPR-3" || res.error.rule_id == "V-EXPR-4")
                    ? "V-UI-5"
                    : res.error.rule_id;
            addCompileError(res.error, file, ptr, rule);
            return false;
        }
        if (findFailedEntityCause(res.expr).has_value()) {
            return false;
        }
        for (const std::string& rp : res.expr.referenced_params) {
            const ParameterDef* pdef = m_pkg.findParameter(rp);
            if (pdef != nullptr && pdef->uses_port_in_static) {
                addError("V-UI-5", file, ptr,
                         "port-bound parameter '" + rp + "' cannot be used in panel filter expressions",
                         0, 0, rp);
                return false;
            }
        }
        recordExprUsage(res.expr);
        out_be.compiled_expr = std::move(res.expr);
        return true;
    };

    auto parseSelector = [&](const std::string& raw_str,
                             const std::string& file,
                             const std::string& ptr,
                             bool allow_display_name,
                             GroupKeySelector& out_sel) -> bool {
        out_sel = GroupKeySelector{};
        out_sel.raw = raw_str;

        const size_t dot = raw_str.find('.');
        if (dot == std::string::npos || dot == 0 || dot + 1 >= raw_str.size() ||
            raw_str.find('.', dot + 1) != std::string::npos) {
            addError("V-UI-5", file, ptr,
                     "invalid selector '" + raw_str +
                         "' (expected machine.id, recipe.category, param.<id>, machine.<attr>, or recipe.<attr>)",
                     0, 0, raw_str);
            return false;
        }
        const std::string ns = raw_str.substr(0, dot);
        const std::string field = raw_str.substr(dot + 1);

        if (ns == "machine") {
            if (field == "id") {
                out_sel.kind = GroupKeyKind::MachineId;
                return true;
            }
            if (allow_display_name && field == "name") {
                out_sel.kind = GroupKeyKind::MachineName;
                return true;
            }
            if (field == "speed") {
                out_sel.kind = GroupKeyKind::MachineSpeed;
                return true;
            }
            auto ait = m_pkg.attributes.find("machine");
            if (ait != m_pkg.attributes.end() && ait->second.count(field)) {
                out_sel.kind = GroupKeyKind::MachineAttr;
                out_sel.field = field;
                return true;
            }
            std::vector<std::string> cands = {"id", "speed"};
            if (allow_display_name) cands.push_back("name");
            if (ait != m_pkg.attributes.end()) {
                for (const auto& [k, _] : ait->second) cands.push_back(k);
            }
            std::string msg = "unknown machine selector '" + raw_str + "'";
            if (auto sug = expr::findBestSuggestion(field, cands, &m_suggestionBudget)) {
                msg += " (did you mean 'machine." + *sug + "'?)";
            }
            addError("V-UI-5", file, ptr, std::move(msg), 0, 0, raw_str);
            return false;
        }

        if (ns == "recipe") {
            if (field == "category") {
                out_sel.kind = GroupKeyKind::RecipeCategory;
                return true;
            }
            if (field == "id") {
                out_sel.kind = GroupKeyKind::RecipeId;
                return true;
            }
            if (allow_display_name && field == "name") {
                out_sel.kind = GroupKeyKind::RecipeName;
                return true;
            }
            auto ait = m_pkg.attributes.find("recipe");
            if (ait != m_pkg.attributes.end() && ait->second.count(field)) {
                out_sel.kind = GroupKeyKind::RecipeAttr;
                out_sel.field = field;
                return true;
            }
            std::vector<std::string> cands = {"category", "id"};
            if (allow_display_name) cands.push_back("name");
            if (ait != m_pkg.attributes.end()) {
                for (const auto& [k, _] : ait->second) cands.push_back(k);
            }
            std::string msg = "unknown recipe selector '" + raw_str + "'";
            if (auto sug = expr::findBestSuggestion(field, cands, &m_suggestionBudget)) {
                msg += " (did you mean 'recipe." + *sug + "'?)";
            }
            addError("V-UI-5", file, ptr, std::move(msg), 0, 0, raw_str);
            return false;
        }

        if (ns == "param") {
            if (m_failedParameters.count(field)) {
                return false;
            }
            const ParameterDef* pdef = m_pkg.findParameter(field);
            if (pdef == nullptr) {
                auto cands = collectParamCandidates();
                std::string msg = "unknown parameter '" + field + "' in selector '" + raw_str + "'";
                if (auto sug = expr::findBestSuggestion(field, cands, &m_suggestionBudget)) {
                    msg += " (did you mean 'param." + *sug + "'?)";
                }
                addError("V-UI-5", file, ptr, std::move(msg), 0, 0, field);
                return false;
            }
            if (pdef->uses_port_in_static) {
                addError("V-UI-5", file, ptr,
                         "port-bound parameter '" + field + "' cannot be used as a group/row selector",
                         0, 0, field);
                return false;
            }
            out_sel.kind = GroupKeyKind::Param;
            out_sel.field = field;
            m_usedParameters.insert(field);
            return true;
        }

        addError("V-UI-5", file, ptr,
                 "invalid selector '" + raw_str +
                     "' (expected machine.id, recipe.category, param.<id>, machine.<attr>, or recipe.<attr>)",
                 0, 0, raw_str);
        return false;
    };

    auto parseSection = [&](const json& sj,
                            const std::string& file,
                            const std::string& ptr,
                            PanelSectionDef& out_sec) -> bool {
        out_sec = PanelSectionDef{};
        if (!sj.is_object()) {
            addError("V-STRUCT-2", file, ptr,
                     "expected object for panel section, got " + jsonTypeName(sj));
            return false;
        }
        if (!sj.contains("kind")) {
            addError("V-UI-5", file, ptr + "/kind", "panel section requires 'kind'");
            return false;
        }
        if (!sj["kind"].is_string()) {
            addError("V-STRUCT-2", file, ptr + "/kind",
                     "expected string for 'kind', got " + jsonTypeName(sj["kind"]));
            return false;
        }
        const std::string kindStr = sj["kind"].get<std::string>();
        if (kindStr == "metrics_summary") {
            out_sec.kind = PanelBlockKind::MetricsSummary;
            out_sec.title = "Metrics";
        } else if (kindStr == "group_breakdown") {
            out_sec.kind = PanelBlockKind::GroupBreakdown;
            out_sec.title = "Breakdown";
        } else if (kindStr == "resource_balance") {
            out_sec.kind = PanelBlockKind::ResourceBalance;
            out_sec.title = "Resource I/O Balance";
        } else if (kindStr == "globals_group") {
            out_sec.kind = PanelBlockKind::GlobalsGroup;
            out_sec.title = "Globals";
        } else if (kindStr == "node_list") {
            out_sec.kind = PanelBlockKind::NodeList;
            out_sec.title = "Nodes";
        } else {
            addError("V-UI-5", file, ptr + "/kind",
                     "invalid panel section kind '" + kindStr +
                         "' (expected 'metrics_summary', 'group_breakdown', 'resource_balance', 'globals_group', or 'node_list')",
                     0, 0, kindStr);
            return false;
        }

        bool ok = true;
        switch (out_sec.kind) {
            case PanelBlockKind::MetricsSummary:
                ok = checkAllowedKeys(sj, file, ptr, kMetricsSummaryKeys) && ok;
                break;
            case PanelBlockKind::GroupBreakdown:
                ok = checkAllowedKeys(sj, file, ptr, kGroupBreakdownKeys) && ok;
                break;
            case PanelBlockKind::ResourceBalance:
                ok = checkAllowedKeys(sj, file, ptr, kResourceBalanceKeys) && ok;
                break;
            case PanelBlockKind::GlobalsGroup:
                ok = checkAllowedKeys(sj, file, ptr, kGlobalsGroupKeys) && ok;
                break;
            case PanelBlockKind::NodeList:
                ok = checkAllowedKeys(sj, file, ptr, kNodeListKeys) && ok;
                break;
        }

        if (sj.contains("title")) {
            if (!sj["title"].is_string()) {
                addError("V-STRUCT-2", file, ptr + "/title",
                         "expected string for 'title', got " + jsonTypeName(sj["title"]));
                ok = false;
            } else {
                out_sec.title = sj["title"].get<std::string>();
            }
        }
        if (sj.contains("default_open")) {
            if (!sj["default_open"].is_boolean()) {
                addError("V-STRUCT-2", file, ptr + "/default_open",
                         "expected bool for 'default_open', got " + jsonTypeName(sj["default_open"]));
                ok = false;
            } else {
                out_sec.default_open = sj["default_open"].get<bool>();
            }
        }
        if (sj.contains("notes")) {
            if (!sj["notes"].is_string()) {
                addError("V-STRUCT-2", file, ptr + "/notes",
                         "expected string for 'notes', got " + jsonTypeName(sj["notes"]));
                ok = false;
            } else {
                out_sec.notes = sj["notes"].get<std::string>();
            }
        }
        if (!compilePanelVisibleIf(sj, file, ptr + "/visible_if", out_sec.visible_if)) {
            ok = false;
        }

        if (out_sec.kind == PanelBlockKind::MetricsSummary) {
            if (sj.contains("metrics")) {
                const json& marr = sj["metrics"];
                const std::string mptr = ptr + "/metrics";
                if (!marr.is_array()) {
                    addError("V-STRUCT-2", file, mptr,
                             "expected array for 'metrics', got " + jsonTypeName(marr));
                    ok = false;
                } else {
                    out_sec.has_explicit_metrics = true;
                    for (size_t i = 0; i < marr.size(); ++i) {
                        const std::string eptr = mptr + "/" + std::to_string(i);
                        if (!marr[i].is_string()) {
                            addError("V-STRUCT-2", file, eptr,
                                     "expected metric id string, got " + jsonTypeName(marr[i]));
                            ok = false;
                            continue;
                        }
                        const std::string mid = marr[i].get<std::string>();
                        if (!validateAggregatableMetric(mid, file, eptr, "metrics_summary")) {
                            ok = false;
                        } else {
                            out_sec.metrics.push_back(mid);
                        }
                    }
                }
            }
        } else if (out_sec.kind == PanelBlockKind::GroupBreakdown) {
            if (sj.contains("group_by")) {
                const json& garr = sj["group_by"];
                const std::string gptr = ptr + "/group_by";
                if (!garr.is_array()) {
                    addError("V-STRUCT-2", file, gptr,
                             "expected array for 'group_by', got " + jsonTypeName(garr));
                    ok = false;
                } else if (garr.empty()) {
                    addError("V-UI-5", file, gptr,
                             "group_breakdown 'group_by' must contain at least one selector");
                    ok = false;
                } else {
                    for (size_t i = 0; i < garr.size(); ++i) {
                        const std::string eptr = gptr + "/" + std::to_string(i);
                        if (!garr[i].is_string()) {
                            addError("V-STRUCT-2", file, eptr,
                                     "expected selector string in 'group_by', got " + jsonTypeName(garr[i]));
                            ok = false;
                            continue;
                        }
                        GroupKeySelector sel;
                        if (!parseSelector(garr[i].get<std::string>(), file, eptr,
                                           /*allow_display_name=*/false, sel)) {
                            ok = false;
                        } else {
                            out_sec.group_by.push_back(std::move(sel));
                        }
                    }
                }
            } else {
                out_sec.group_by.push_back(GroupKeySelector{GroupKeyKind::MachineId, {}, "machine.id"});
            }

            if (!compilePanelFilter(sj, file, ptr + "/filter", out_sec.filter)) {
                ok = false;
            }

            if (sj.contains("count_rounding")) {
                const std::string crptr = ptr + "/count_rounding";
                if (!sj["count_rounding"].is_string()) {
                    addError("V-STRUCT-2", file, crptr,
                             "expected string for 'count_rounding', got " + jsonTypeName(sj["count_rounding"]));
                    ok = false;
                } else {
                    const std::string cr = sj["count_rounding"].get<std::string>();
                    if (cr == "sum_ceil") {
                        out_sec.count_rounding = CountRoundingMode::SumCeil;
                    } else if (cr == "ceil_sum") {
                        out_sec.count_rounding = CountRoundingMode::CeilSum;
                    } else {
                        addError("V-UI-5", file, crptr,
                                 "invalid count_rounding '" + cr + "' (expected 'sum_ceil' or 'ceil_sum')",
                                 0, 0, cr);
                        ok = false;
                    }
                }
            }

            if (sj.contains("row")) {
                const json& rj = sj["row"];
                const std::string rptr = ptr + "/row";
                if (!rj.is_object()) {
                    addError("V-STRUCT-2", file, rptr,
                             "expected object for 'row', got " + jsonTypeName(rj));
                    ok = false;
                } else {
                    ok = checkAllowedKeys(rj, file, rptr, kGroupRowKeys) && ok;
                    if (rj.contains("notes") && rj["notes"].is_string()) {
                        out_sec.row.notes = rj["notes"].get<std::string>();
                    }
                    if (rj.contains("icon")) {
                        const std::string iptr = rptr + "/icon";
                        if (!rj["icon"].is_string()) {
                            addError("V-STRUCT-2", file, iptr,
                                     "expected string for 'row.icon', got " + jsonTypeName(rj["icon"]));
                            ok = false;
                        } else {
                            const std::string iconStr = rj["icon"].get<std::string>();
                            if (iconStr == "node_icon") {
                                out_sec.row.icon_mode = GroupRowIconMode::NodeIcon;
                            } else if (iconStr == "machine") {
                                out_sec.row.icon_mode = GroupRowIconMode::Machine;
                            } else if (iconStr == "none") {
                                out_sec.row.icon_mode = GroupRowIconMode::None;
                            } else if (iconStr.rfind("param.", 0) == 0 && iconStr.size() > 6) {
                                const std::string pid = iconStr.substr(6);
                                if (m_failedParameters.count(pid)) {
                                    ok = false;
                                } else {
                                    const ParameterDef* pdef = m_pkg.findParameter(pid);
                                    if (pdef == nullptr) {
                                        auto cands = collectParamCandidates();
                                        std::string msg = "unknown parameter '" + pid + "' in row.icon";
                                        if (auto sug = expr::findBestSuggestion(pid, cands, &m_suggestionBudget)) {
                                            msg += " (did you mean 'param." + *sug + "'?)";
                                        }
                                        addError("V-UI-5", file, iptr, std::move(msg), 0, 0, pid);
                                        ok = false;
                                    } else if (pdef->uses_port_in_static ||
                                               (pdef->type != ParameterType::Enum &&
                                                pdef->type != ParameterType::ResourceChoice)) {
                                        addError("V-UI-5", file, iptr,
                                                 "row.icon parameter '" + pid +
                                                     "' must be a non-port-bound 'enum' or 'resource_choice' parameter",
                                                 0, 0, pid);
                                        ok = false;
                                    } else {
                                        out_sec.row.icon_mode = GroupRowIconMode::Param;
                                        out_sec.row.icon_param_id = pid;
                                        m_usedParameters.insert(pid);
                                    }
                                }
                            } else {
                                addError("V-UI-5", file, iptr,
                                         "invalid row.icon '" + iconStr +
                                             "' (expected 'node_icon', 'machine', 'none', or 'param.<id>')",
                                         0, 0, iconStr);
                                ok = false;
                            }
                        }
                    }
                    if (rj.contains("label")) {
                        const std::string lptr = rptr + "/label";
                        if (!rj["label"].is_string()) {
                            addError("V-STRUCT-2", file, lptr,
                                     "expected selector string for 'row.label', got " + jsonTypeName(rj["label"]));
                            ok = false;
                        } else {
                            GroupKeySelector lsel;
                            if (!parseSelector(rj["label"].get<std::string>(), file, lptr,
                                               /*allow_display_name=*/true, lsel)) {
                                ok = false;
                            } else {
                                out_sec.row.label = std::move(lsel);
                            }
                        }
                    }
                    if (rj.contains("badge")) {
                        const std::string bptr = rptr + "/badge";
                        if (rj["badge"].is_null()) {
                            out_sec.row.badge = std::nullopt;
                            out_sec.row.badge_explicitly_null = true;
                        } else if (!rj["badge"].is_string()) {
                            addError("V-STRUCT-2", file, bptr,
                                     "expected selector string or null for 'row.badge', got " +
                                         jsonTypeName(rj["badge"]));
                            ok = false;
                        } else {
                            GroupKeySelector bsel;
                            if (!parseSelector(rj["badge"].get<std::string>(), file, bptr,
                                               /*allow_display_name=*/true, bsel)) {
                                ok = false;
                            } else {
                                out_sec.row.badge = std::move(bsel);
                            }
                        }
                    }
                    if (rj.contains("show_exact")) {
                        if (!rj["show_exact"].is_boolean()) {
                            addError("V-STRUCT-2", file, rptr + "/show_exact",
                                     "expected bool for 'row.show_exact', got " +
                                         jsonTypeName(rj["show_exact"]));
                            ok = false;
                        } else {
                            out_sec.row.show_exact = rj["show_exact"].get<bool>();
                        }
                    }
                    if (rj.contains("show_rounded")) {
                        if (!rj["show_rounded"].is_boolean()) {
                            addError("V-STRUCT-2", file, rptr + "/show_rounded",
                                     "expected bool for 'row.show_rounded', got " +
                                         jsonTypeName(rj["show_rounded"]));
                            ok = false;
                        } else {
                            out_sec.row.show_rounded = rj["show_rounded"].get<bool>();
                        }
                    }
                    if (rj.contains("inline_metric") && !rj["inline_metric"].is_null()) {
                        const std::string imptr = rptr + "/inline_metric";
                        if (!rj["inline_metric"].is_string()) {
                            addError("V-STRUCT-2", file, imptr,
                                     "expected string or null for 'row.inline_metric', got " +
                                         jsonTypeName(rj["inline_metric"]));
                            ok = false;
                        } else {
                            const std::string mid = rj["inline_metric"].get<std::string>();
                            if (!mid.empty()) {
                                if (!validateAggregatableMetric(mid, file, imptr, "group_breakdown.row.inline_metric")) {
                                    ok = false;
                                } else {
                                    out_sec.row.inline_metric = mid;
                                }
                            }
                        }
                    }
                }
            }

            if (sj.contains("tooltip")) {
                const json& tj = sj["tooltip"];
                const std::string tptr = ptr + "/tooltip";
                if (!tj.is_object()) {
                    addError("V-STRUCT-2", file, tptr,
                             "expected object for 'tooltip', got " + jsonTypeName(tj));
                    ok = false;
                } else {
                    ok = checkAllowedKeys(tj, file, tptr, kGroupTooltipKeys) && ok;
                    if (tj.contains("notes") && tj["notes"].is_string()) {
                        out_sec.tooltip.notes = tj["notes"].get<std::string>();
                    }
                    if (tj.contains("metrics")) {
                        const json& tm = tj["metrics"];
                        const std::string tmptr = tptr + "/metrics";
                        if (tm.is_string()) {
                            const std::string s = tm.get<std::string>();
                            if (s == "all") {
                                out_sec.tooltip.metrics_mode = GroupTooltipMetricsMode::All;
                            } else if (s == "none") {
                                out_sec.tooltip.metrics_mode = GroupTooltipMetricsMode::None;
                            } else {
                                addError("V-UI-5", file, tmptr,
                                         "invalid tooltip.metrics '" + s +
                                             "' (expected 'all', 'none', or array of metric ids)",
                                         0, 0, s);
                                ok = false;
                            }
                        } else if (tm.is_array()) {
                            out_sec.tooltip.metrics_mode = GroupTooltipMetricsMode::Explicit;
                            for (size_t i = 0; i < tm.size(); ++i) {
                                const std::string eptr = tmptr + "/" + std::to_string(i);
                                if (!tm[i].is_string()) {
                                    addError("V-STRUCT-2", file, eptr,
                                             "expected metric id string, got " + jsonTypeName(tm[i]));
                                    ok = false;
                                    continue;
                                }
                                const std::string mid = tm[i].get<std::string>();
                                if (!validateAggregatableMetric(mid, file, eptr, "group_breakdown.tooltip.metrics")) {
                                    ok = false;
                                } else {
                                    out_sec.tooltip.metrics.push_back(mid);
                                }
                            }
                        } else {
                            addError("V-STRUCT-2", file, tmptr,
                                     "expected 'all', 'none', or array for 'tooltip.metrics', got " +
                                         jsonTypeName(tm));
                            ok = false;
                        }
                    }
                    if (tj.contains("show_nodes")) {
                        if (!tj["show_nodes"].is_boolean()) {
                            addError("V-STRUCT-2", file, tptr + "/show_nodes",
                                     "expected bool for 'tooltip.show_nodes', got " +
                                         jsonTypeName(tj["show_nodes"]));
                            ok = false;
                        } else {
                            out_sec.tooltip.show_nodes = tj["show_nodes"].get<bool>();
                        }
                    }
                }
            }

            if (sj.contains("sort")) {
                const std::string sptr = ptr + "/sort";
                if (!sj["sort"].is_string()) {
                    addError("V-STRUCT-2", file, sptr,
                             "expected string for 'sort', got " + jsonTypeName(sj["sort"]));
                    ok = false;
                } else {
                    const std::string s = sj["sort"].get<std::string>();
                    if (s == "rounded_desc") out_sec.sort = GroupBreakdownSort::RoundedDesc;
                    else if (s == "rounded_asc") out_sec.sort = GroupBreakdownSort::RoundedAsc;
                    else if (s == "exact_desc") out_sec.sort = GroupBreakdownSort::ExactDesc;
                    else if (s == "exact_asc") out_sec.sort = GroupBreakdownSort::ExactAsc;
                    else if (s == "label_asc" || s == "name_asc") out_sec.sort = GroupBreakdownSort::LabelAsc;
                    else if (s == "label_desc" || s == "name_desc") out_sec.sort = GroupBreakdownSort::LabelDesc;
                    else if (s == "metric_desc") {
                        out_sec.sort = GroupBreakdownSort::MetricDesc;
                        if (!out_sec.row.inline_metric.has_value()) {
                            addError("V-UI-5", file, sptr,
                                     "sort 'metric_desc' requires 'row.inline_metric' to be set",
                                     0, 0, s);
                            ok = false;
                        }
                    } else if (s == "metric_asc") {
                        out_sec.sort = GroupBreakdownSort::MetricAsc;
                        if (!out_sec.row.inline_metric.has_value()) {
                            addError("V-UI-5", file, sptr,
                                     "sort 'metric_asc' requires 'row.inline_metric' to be set",
                                     0, 0, s);
                            ok = false;
                        }
                    } else {
                        addError("V-UI-5", file, sptr,
                                 "invalid group_breakdown sort '" + s +
                                     "' (expected 'rounded_desc', 'rounded_asc', 'exact_desc', 'exact_asc', 'label_asc', 'label_desc', 'metric_desc', or 'metric_asc')",
                                 0, 0, s);
                        ok = false;
                    }
                }
            }
        } else if (out_sec.kind == PanelBlockKind::ResourceBalance) {
            if (sj.contains("resource_kinds")) {
                const json& rks = sj["resource_kinds"];
                const std::string rkptr = ptr + "/resource_kinds";
                if (!rks.is_array()) {
                    addError("V-STRUCT-2", file, rkptr,
                             "expected array for 'resource_kinds', got " + jsonTypeName(rks));
                    ok = false;
                } else {
                    for (size_t i = 0; i < rks.size(); ++i) {
                        const std::string eptr = rkptr + "/" + std::to_string(i);
                        if (!rks[i].is_string()) {
                            addError("V-STRUCT-2", file, eptr,
                                     "expected resource kind string, got " + jsonTypeName(rks[i]));
                            ok = false;
                            continue;
                        }
                        const std::string rkid = rks[i].get<std::string>();
                        if (m_pkg.findResourceKind(rkid) == nullptr) {
                            auto cands = collectResourceKindCandidates();
                            std::string msg = "unknown resource_kind '" + rkid + "' in resource_balance";
                            if (auto sug = expr::findBestSuggestion(rkid, cands, &m_suggestionBudget)) {
                                msg += " (did you mean '" + *sug + "'?)";
                            }
                            addError("V-UI-5", file, eptr, std::move(msg), 0, 0, rkid);
                            ok = false;
                        } else {
                            out_sec.resource_kinds.push_back(rkid);
                        }
                    }
                }
            }
            for (auto [fieldName, targetBool] : std::array<std::pair<const char*, bool*>, 3>{
                     std::pair{"show_inputs", &out_sec.show_inputs},
                     std::pair{"show_outputs", &out_sec.show_outputs},
                     std::pair{"show_excess", &out_sec.show_excess}}) {
                if (sj.contains(fieldName)) {
                    if (!sj[fieldName].is_boolean()) {
                        addError("V-STRUCT-2", file, ptr + "/" + fieldName,
                                 std::string("expected bool for '") + fieldName + "', got " +
                                     jsonTypeName(sj[fieldName]));
                        ok = false;
                    } else {
                        *targetBool = sj[fieldName].get<bool>();
                    }
                }
            }
        } else if (out_sec.kind == PanelBlockKind::GlobalsGroup) {
            if (sj.contains("globals")) {
                const json& garr = sj["globals"];
                const std::string gptr = ptr + "/globals";
                if (!garr.is_array()) {
                    addError("V-STRUCT-2", file, gptr,
                             "expected array for 'globals', got " + jsonTypeName(garr));
                    ok = false;
                } else {
                    out_sec.has_explicit_globals = true;
                    for (size_t i = 0; i < garr.size(); ++i) {
                        const std::string eptr = gptr + "/" + std::to_string(i);
                        if (!garr[i].is_string()) {
                            addError("V-STRUCT-2", file, eptr,
                                     "expected global id string, got " + jsonTypeName(garr[i]));
                            ok = false;
                            continue;
                        }
                        const std::string gid = garr[i].get<std::string>();
                        if (m_failedGlobals.count(gid)) {
                            ok = false;
                        } else if (m_pkg.findGlobal(gid) == nullptr) {
                            auto cands = collectGlobalCandidates();
                            std::string msg = "unknown global '" + gid + "' in globals_group";
                            if (auto sug = expr::findBestSuggestion(gid, cands, &m_suggestionBudget)) {
                                msg += " (did you mean '" + *sug + "'?)";
                            }
                            addError("V-UI-5", file, eptr, std::move(msg), 0, 0, gid);
                            ok = false;
                        } else {
                            out_sec.globals.push_back(gid);
                        }
                    }
                }
            }
        } else if (out_sec.kind == PanelBlockKind::NodeList) {
            if (!compilePanelFilter(sj, file, ptr + "/filter", out_sec.filter)) {
                ok = false;
            }
            if (sj.contains("columns")) {
                const json& carr = sj["columns"];
                const std::string cptr = ptr + "/columns";
                if (!carr.is_array()) {
                    addError("V-STRUCT-2", file, cptr,
                             "expected array for 'columns', got " + jsonTypeName(carr));
                    ok = false;
                } else {
                    for (size_t i = 0; i < carr.size(); ++i) {
                        const std::string eptr = cptr + "/" + std::to_string(i);
                        if (!carr[i].is_string()) {
                            addError("V-STRUCT-2", file, eptr,
                                     "expected column id string, got " + jsonTypeName(carr[i]));
                            ok = false;
                            continue;
                        }
                        const std::string col = carr[i].get<std::string>();
                        if (col == "machine_count") {
                            out_sec.columns.push_back(col);
                        } else if (col.rfind("param.", 0) == 0) {
                            const std::string pid = col.substr(6);
                            if (pid.empty()) {
                                addError("V-UI-5", file, eptr,
                                         "invalid parameter column 'param.' in node_list",
                                         0, 0, col);
                                ok = false;
                            } else if (m_failedParameters.count(pid)) {
                                ok = false;
                            } else {
                                const ParameterDef* pdef = m_pkg.findParameter(pid);
                                if (pdef == nullptr) {
                                    auto cands = collectParamCandidates();
                                    std::string msg = "unknown parameter '" + pid + "' in node_list column '" + col + "'";
                                    if (auto sug = expr::findBestSuggestion(pid, cands, &m_suggestionBudget)) {
                                        msg += " (did you mean 'param." + *sug + "'?)";
                                    }
                                    addError("V-UI-5", file, eptr, std::move(msg), 0, 0, pid);
                                    ok = false;
                                } else if (pdef->uses_port_in_static) {
                                    addError("V-UI-5", file, eptr,
                                             "port-bound parameter '" + pid + "' cannot be used as a node_list column",
                                             0, 0, pid);
                                    ok = false;
                                } else {
                                    m_usedParameters.insert(pid);
                                    out_sec.columns.push_back(col);
                                }
                            }
                        } else if (m_failedMetrics.count(col)) {
                            ok = false;
                        } else if (m_pkg.findMetric(col) == nullptr) {
                            auto cands = collectMetricCandidates();
                            cands.push_back("machine_count");
                            for (const auto& p : m_pkg.parameters) {
                                cands.push_back("param." + p.id);
                            }
                            std::string msg = "unknown column '" + col + "' in node_list";
                            if (auto sug = expr::findBestSuggestion(col, cands, &m_suggestionBudget)) {
                                msg += " (did you mean '" + *sug + "'?)";
                            }
                            addError("V-UI-5", file, eptr, std::move(msg), 0, 0, col);
                            ok = false;
                        } else {
                            out_sec.columns.push_back(col);
                        }
                    }
                }
            } else {
                out_sec.columns.push_back("machine_count");
            }
        }

        return ok;
    };

    // 1. Parse totals_sections
    if (m_hasRawTotalsSections) {
        m_pkg.has_totals_sections = true;
        EntityScope entity_scope(m_currentEntity, "totals_sections");
        for (const RawArrayItem& item : m_rawTotalsSections) {
            PanelSectionDef sec;
            if (parseSection(item.value, item.file, item.json_pointer, sec)) {
                m_pkg.totals_sections.push_back(std::move(sec));
            } else {
                markDropped("totals_sections", "section:" + std::to_string(item.index_in_file));
            }
        }
    }

    // 2. Parse standalone panels[]
    std::unordered_map<std::string, std::string> seen_panel_locs;
    for (const RawArrayItem& item : m_rawPanels) {
        const json& pj = item.value;
        if (!pj.is_object()) {
            addError("V-STRUCT-2", item.file, item.json_pointer,
                     "expected object for panel, got " + jsonTypeName(pj));
            markDropped("panels", "panel:" + std::to_string(item.index_in_file));
            continue;
        }

        std::string panelId;
        bool pok = checkAllowedKeys(pj, item.file, item.json_pointer, kPanelKeys);

        if (!pj.contains("id")) {
            addError("V-UI-5", item.file, item.json_pointer + "/id", "panel requires 'id'");
            pok = false;
        } else if (!pj["id"].is_string()) {
            addError("V-STRUCT-2", item.file, item.json_pointer + "/id",
                     "expected string for 'id', got " + jsonTypeName(pj["id"]));
            pok = false;
        } else {
            panelId = pj["id"].get<std::string>();
            if (!expr::isValidSlugId(panelId)) {
                addError("V-ID-1", item.file, item.json_pointer + "/id",
                         "invalid panel id '" + panelId + "' (must match [a-z0-9_-]+)",
                         0, 0, panelId);
                pok = false;
            } else if (auto it = seen_panel_locs.find(panelId); it != seen_panel_locs.end()) {
                addError("V-UI-5", item.file, item.json_pointer + "/id",
                         "duplicate panel id '" + panelId + "' (first defined at " + it->second + ")",
                         0, 0, panelId);
                pok = false;
            } else {
                seen_panel_locs.emplace(panelId, item.file + ": " + item.json_pointer);
            }
        }

        EntityScope entity_scope(
            m_currentEntity,
            panelId.empty() ? ("panel:" + std::to_string(item.index_in_file)) : ("panel:" + panelId));

        CustomPanelDef pdef;
        pdef.id = panelId;
        pdef.title = panelId;

        if (pj.contains("title")) {
            if (!pj["title"].is_string()) {
                addError("V-STRUCT-2", item.file, item.json_pointer + "/title",
                         "expected string for 'title', got " + jsonTypeName(pj["title"]));
                pok = false;
            } else {
                pdef.title = pj["title"].get<std::string>();
                if (pdef.title.empty()) {
                    addError("V-UI-5", item.file, item.json_pointer + "/title",
                             "panel 'title' must not be empty");
                    pok = false;
                }
            }
        }
        if (pj.contains("default_open")) {
            if (!pj["default_open"].is_boolean()) {
                addError("V-STRUCT-2", item.file, item.json_pointer + "/default_open",
                         "expected bool for 'default_open', got " + jsonTypeName(pj["default_open"]));
                pok = false;
            } else {
                pdef.default_open = pj["default_open"].get<bool>();
            }
        }
        if (pj.contains("notes")) {
            if (!pj["notes"].is_string()) {
                addError("V-STRUCT-2", item.file, item.json_pointer + "/notes",
                         "expected string for 'notes', got " + jsonTypeName(pj["notes"]));
                pok = false;
            } else {
                pdef.notes = pj["notes"].get<std::string>();
            }
        }
        if (!compilePanelVisibleIf(pj, item.file, item.json_pointer + "/visible_if", pdef.visible_if)) {
            pok = false;
        }

        if (!pj.contains("sections")) {
            addError("V-UI-5", item.file, item.json_pointer + "/sections",
                     "panel '" + panelId + "' requires 'sections'");
            pok = false;
        } else if (!pj["sections"].is_array()) {
            addError("V-STRUCT-2", item.file, item.json_pointer + "/sections",
                     "expected array for 'sections', got " + jsonTypeName(pj["sections"]));
            pok = false;
        } else {
            const json& sarr = pj["sections"];
            for (size_t i = 0; i < sarr.size(); ++i) {
                PanelSectionDef sec;
                if (parseSection(sarr[i], item.file,
                                 item.json_pointer + "/sections/" + std::to_string(i), sec)) {
                    pdef.sections.push_back(std::move(sec));
                } else {
                    pok = false;
                }
            }
        }

        if (pok) {
            m_pkg.panels.push_back(std::move(pdef));
        } else {
            markDropped("panels", panelId.empty() ? ("panel:" + std::to_string(item.index_in_file)) : panelId);
        }
    }
}


} // namespace gamedata::loader_detail
