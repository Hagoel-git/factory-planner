#include "core/data/GameDataLoaderInternal.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace gamedata::loader_detail {

// ========================================================================
// Stage 1: game, resource_kinds, attributes (§2.2, §2.4, §2.5)
// ========================================================================

void PackageLoader::runStage1() {
    // 1. Validate game object fields and game.attrs
    const json& game_obj = m_manifestJson["game"];
    static const std::vector<std::string> kGameKeys = {
        "attrs", "data_version", "id", "name", "notes"
    };
    checkAllowedKeys(game_obj, "game.json", "/game", kGameKeys);

    if (game_obj.contains("name")) {
        if (!game_obj["name"].is_string()) {
            addError("V-STRUCT-2", "game.json", "/game/name",
                     "expected string for 'name', got " + jsonTypeName(game_obj["name"]));
            m_pkg.game.name = m_pkg.game.id;
        } else {
            m_pkg.game.name = game_obj["name"].get<std::string>();
        }
    } else {
        m_pkg.game.name = m_pkg.game.id;
    }

    if (game_obj.contains("data_version")) {
        if (!game_obj["data_version"].is_string()) {
            addError("V-STRUCT-2", "game.json", "/game/data_version",
                     "expected string for 'data_version', got " + jsonTypeName(game_obj["data_version"]));
        } else {
            m_pkg.game.data_version = game_obj["data_version"].get<std::string>();
        }
    }

    if (game_obj.contains("attrs")) {
        const json& gattrs = game_obj["attrs"];
        if (!gattrs.is_object()) {
            addError("V-STRUCT-2", "game.json", "/game/attrs",
                     "expected object for 'game.attrs', got " + jsonTypeName(gattrs));
        } else {
            for (auto it = gattrs.begin(); it != gattrs.end(); ++it) {
                const std::string& k = it.key();
                std::string ptr = "/game/attrs/" + k;
                if (!expr::isValidIdentifierId(k)) {
                    addError("V-ID-1", "game.json", ptr,
                             "invalid game attribute name '" + k + "' (must match [a-z_][a-z0-9_]*)");
                    m_failedAttrs["game"].insert(k);
                    markDropped("attributes", "game." + k);
                    continue;
                }
                if (isBuiltinEntityField("game", k) || expr::isLexerKeyword(k)) {
                    addError("V-ATTR-2", "game.json", ptr,
                             "'" + k + "' shadows a built-in game field or reserved keyword");
                    m_failedAttrs["game"].insert(k);
                    markDropped("attributes", "game." + k);
                    continue;
                }
                const json& val = it.value();
                if (val.is_number()) {
                    double d = val.get<double>();
                    if (!std::isfinite(d)) {
                        addError("V-ATTR-2", "game.json", ptr, "game attribute must be a finite number");
                        m_failedAttrs["game"].insert(k);
                        markDropped("attributes", "game." + k);
                        continue;
                    }
                    m_pkg.game.attrs[k] = expr::EvalValue::number(d);
                    m_pkg.game.attr_types[k] = expr::AttrType::Number;
                } else if (val.is_boolean()) {
                    m_pkg.game.attrs[k] = expr::EvalValue::boolean(val.get<bool>());
                    m_pkg.game.attr_types[k] = expr::AttrType::Bool;
                } else if (val.is_string()) {
                    m_pkg.game.attrs[k] = expr::EvalValue::string(val.get<std::string>());
                    m_pkg.game.attr_types[k] = expr::AttrType::String;
                } else {
                    addError("V-ATTR-2", "game.json", ptr,
                             "game attribute must be number, bool, or string, got " + jsonTypeName(val));
                    m_failedAttrs["game"].insert(k);
                    markDropped("attributes", "game." + k);
                }
            }
        }
    }

    // 2. Validate resource_kinds (default 'item' always present unless overridden)
    if (m_rawResourceKinds.find("item") == m_rawResourceKinds.end()) {
        ResourceKindDef def_item;
        def_item.id = "item";
        def_item.label = "Item";
        def_item.display_unit = "";
        def_item.display_scale = 1.0;
        m_pkg.resource_kind_index["item"] = m_pkg.resource_kinds.size();
        m_pkg.resource_kinds.push_back(std::move(def_item));
    }

    static const std::vector<std::string> kResourceKindKeys = {
        "color", "display_scale", "display_unit", "label", "notes", "rate_invariant"
    };

    for (const std::string& kind_id : m_resourceKindOrder) {
        EntityScope entity_scope(m_currentEntity, "resource_kind:" + kind_id);
        const RawEntry& raw = m_rawResourceKinds.at(kind_id);
        bool ok = true;
        if (!expr::isValidSlugId(kind_id)) {
            addError("V-ID-1", raw.file, raw.json_pointer,
                     "invalid resource_kind id '" + kind_id + "' (must match [a-z0-9_-]+)", 0, 0, kind_id);
            ok = false;
        }
        if (!raw.value.is_object()) {
            addError("V-STRUCT-2", raw.file, raw.json_pointer,
                     "expected object for resource_kind, got " + jsonTypeName(raw.value));
            ok = false;
        } else {
            if (!checkAllowedKeys(raw.value, raw.file, raw.json_pointer, kResourceKindKeys)) {
                ok = false;
            }
            ResourceKindDef def;
            def.id = kind_id;
            def.label = kind_id;
            if (raw.value.contains("label")) {
                if (!raw.value["label"].is_string()) {
                    addError("V-STRUCT-2", raw.file, raw.json_pointer + "/label",
                             "expected string for 'label', got " + jsonTypeName(raw.value["label"]));
                    ok = false;
                } else {
                    def.label = raw.value["label"].get<std::string>();
                }
            }
            if (raw.value.contains("display_unit")) {
                if (!raw.value["display_unit"].is_string()) {
                    addError("V-STRUCT-2", raw.file, raw.json_pointer + "/display_unit",
                             "expected string for 'display_unit', got " +
                                 jsonTypeName(raw.value["display_unit"]));
                    ok = false;
                } else {
                    def.display_unit = raw.value["display_unit"].get<std::string>();
                }
            }
            if (raw.value.contains("display_scale")) {
                if (!raw.value["display_scale"].is_number()) {
                    addError("V-STRUCT-2", raw.file, raw.json_pointer + "/display_scale",
                             "expected number for 'display_scale', got " +
                                 jsonTypeName(raw.value["display_scale"]));
                    ok = false;
                } else {
                    double sc = raw.value["display_scale"].get<double>();
                    if (!std::isfinite(sc) || sc <= 0.0) {
                        addError("V-NUM-1", raw.file, raw.json_pointer + "/display_scale",
                                 "display_scale must be > 0");
                        ok = false;
                    } else {
                        def.display_scale = sc;
                    }
                }
            }
            if (raw.value.contains("rate_invariant")) {
                if (!raw.value["rate_invariant"].is_boolean()) {
                    addError("V-STRUCT-2", raw.file, raw.json_pointer + "/rate_invariant",
                             "expected bool for 'rate_invariant', got " +
                                 jsonTypeName(raw.value["rate_invariant"]));
                    ok = false;
                } else {
                    def.rate_invariant = raw.value["rate_invariant"].get<bool>();
                }
            }
            if (raw.value.contains("color")) {
                if (!raw.value["color"].is_string()) {
                    addError("V-STRUCT-2", raw.file, raw.json_pointer + "/color",
                             "expected string for 'color', got " +
                                 jsonTypeName(raw.value["color"]));
                    ok = false;
                } else {
                    std::string col = raw.value["color"].get<std::string>();
                    if (!isValidHexColor(col)) {
                        addError("V-UI-2", raw.file, raw.json_pointer + "/color",
                                 "invalid hex color '" + col + "' (expected '#RRGGBB')",
                                 0, 0, col);
                        ok = false;
                    } else {
                        def.color = std::move(col);
                    }
                }
            }
            if (ok) {
                m_pkg.resource_kind_index[kind_id] = m_pkg.resource_kinds.size();
                m_pkg.resource_kinds.push_back(std::move(def));
            }
        }
        if (!ok) {
            m_failedResourceKinds.insert(kind_id);
            markDropped("resource_kinds", kind_id);
        }
    }

    // 3. Validate attribute declarations (/attributes/<entity_kind>/<attr_name>)
    for (const char* ek : {"machine", "recipe", "port", "resource"}) {
        const auto& order_vec = m_attributeOrder[ek];
        const auto& raw_map = m_rawAttributes[ek];
        for (const std::string& attr_name : order_vec) {
            EntityScope entity_scope(m_currentEntity, "attribute:" + std::string(ek) + "." + attr_name);
            const RawEntry& raw = raw_map.at(attr_name);
            AttributeDecl decl;
            if (validateAttributeDeclaration(ek, attr_name, raw.value, raw.file, raw.json_pointer, decl)) {
                m_pkg.attributes[ek][attr_name] = std::move(decl);
            } else {
                m_failedAttrs[ek].insert(attr_name);
                markDropped("attributes", std::string(ek) + "." + attr_name);
            }
        }
    }

    // 4. Validate warning waivers (/waive_warnings/*, §9.3)
    static const std::vector<std::string> kWaiverKeys = {
        "match", "notes", "reason", "rule"
    };
    static const std::vector<std::string> kWaivableRules = {
        "V-PAR-5", "V-W-1", "V-W-2", "V-W-3"
    };
    for (const auto& item : m_rawWaivers) {
        const json& wj = item.value;
        bool ok = true;
        if (!wj.is_object()) {
            addError("V-STRUCT-2", item.file, item.json_pointer,
                     "expected object for warning waiver, got " + jsonTypeName(wj));
            markDropped("waive_warnings", item.json_pointer);
            continue;
        }
        if (!checkAllowedKeys(wj, item.file, item.json_pointer, kWaiverKeys)) {
            ok = false;
        }

        WarningWaiver w;
        if (!wj.contains("rule")) {
            addError("V-STRUCT-2", item.file, item.json_pointer + "/rule",
                     "warning waiver requires string 'rule'");
            ok = false;
        } else if (!wj["rule"].is_string()) {
            addError("V-STRUCT-2", item.file, item.json_pointer + "/rule",
                     "expected string for 'rule', got " + jsonTypeName(wj["rule"]));
            ok = false;
        } else {
            w.rule = wj["rule"].get<std::string>();
            if (!isWaivableWarningRule(w.rule)) {
                std::string msg = "cannot waive rule '" + w.rule +
                                  "' (only warning rules V-W-1, V-W-2, V-W-3, V-PAR-5 can be waived)";
                auto sug = expr::findBestSuggestion(w.rule, kWaivableRules, &m_suggestionBudget);
                if (sug.has_value()) {
                    msg += " (did you mean '" + *sug + "'?)";
                }
                addError("V-STRUCT-2", item.file, item.json_pointer + "/rule",
                         std::move(msg), 0, 0, w.rule);
                ok = false;
            }
        }

        if (!wj.contains("match")) {
            addError("V-STRUCT-2", item.file, item.json_pointer + "/match",
                     "warning waiver requires non-empty string 'match'");
            ok = false;
        } else if (!wj["match"].is_string()) {
            addError("V-STRUCT-2", item.file, item.json_pointer + "/match",
                     "expected string for 'match', got " + jsonTypeName(wj["match"]));
            ok = false;
        } else {
            w.match = wj["match"].get<std::string>();
            if (w.match.empty()) {
                addError("V-STRUCT-2", item.file, item.json_pointer + "/match",
                         "warning waiver 'match' pattern cannot be empty");
                ok = false;
            }
        }

        if (wj.contains("reason")) {
            if (!wj["reason"].is_string()) {
                addError("V-STRUCT-2", item.file, item.json_pointer + "/reason",
                         "expected string for 'reason', got " + jsonTypeName(wj["reason"]));
                ok = false;
            } else {
                w.reason = wj["reason"].get<std::string>();
            }
        }

        if (wj.contains("notes") && wj["notes"].is_string()) {
            w.notes = wj["notes"].get<std::string>();
        }

        if (ok) {
            m_pkg.warning_waivers.push_back(std::move(w));
        } else {
            markDropped("waive_warnings", item.json_pointer);
        }
    }
}

bool PackageLoader::validateAttributeDeclaration(
    std::string_view entity_kind,
    const std::string& attr_name,
    const json& j,
    const std::string& file,
    const std::string& ptr,
    AttributeDecl& out_decl) {
    bool ok = true;
    if (!expr::isValidIdentifierId(attr_name)) {
        addError("V-ID-1", file, ptr,
                 "invalid attribute name '" + attr_name + "' (must match [a-z_][a-z0-9_]*)");
        ok = false;
    } else if (isBuiltinEntityField(entity_kind, attr_name)) {
        addError("V-ATTR-2", file, ptr,
                 "'" + attr_name + "' is a built-in " + std::string(entity_kind) + " field");
        ok = false;
    } else if (expr::isLexerKeyword(attr_name)) {
        addError("V-ATTR-2", file, ptr,
                 "'" + attr_name + "' is a reserved keyword");
        ok = false;
    }

    if (!j.is_object()) {
        addError("V-STRUCT-2", file, ptr,
                 "expected object for attribute declaration, got " + jsonTypeName(j));
        return false;
    }

    static const std::vector<std::string> kAttrDeclKeys = {"default", "notes", "type"};
    if (!checkAllowedKeys(j, file, ptr, kAttrDeclKeys)) {
        ok = false;
    }

    if (!j.contains("type") || !j["type"].is_string()) {
        addError("V-ATTR-2", file, ptr + "/type",
                 "attribute declaration requires 'type' ('number', 'bool', or 'string')");
        return false;
    }
    std::string t_str = j["type"].get<std::string>();
    if (t_str == "number") {
        out_decl.type = expr::AttrType::Number;
    } else if (t_str == "bool") {
        out_decl.type = expr::AttrType::Bool;
    } else if (t_str == "string") {
        out_decl.type = expr::AttrType::String;
    } else {
        addError("V-ATTR-2", file, ptr + "/type",
                 "unknown attribute type '" + t_str + "' (expected 'number', 'bool', or 'string')");
        return false;
    }

    if (!j.contains("default")) {
        addError("V-ATTR-2", file, ptr + "/default",
                 "attribute declaration '" + attr_name + "' requires a 'default' value");
        return false;
    }

    const json& def_j = j["default"];
    if (!parseTypedAttrValue(out_decl.type, def_j, file, ptr + "/default", out_decl.default_value)) {
        ok = false;
    }

    out_decl.name = attr_name;
    return ok;
}

bool PackageLoader::parseTypedAttrValue(
    expr::AttrType expected_type,
    const json& val,
    const std::string& file,
    const std::string& ptr,
    expr::EvalValue& out_val) {
    switch (expected_type) {
        case expr::AttrType::Number: {
            if (!val.is_number()) {
                addError("V-ATTR-2", file, ptr,
                         "expected number attribute value, got " + jsonTypeName(val));
                return false;
            }
            double d = val.get<double>();
            if (!std::isfinite(d)) {
                addError("V-ATTR-2", file, ptr, "attribute number value must be finite");
                return false;
            }
            out_val = expr::EvalValue::number(d);
            return true;
        }
        case expr::AttrType::Bool: {
            if (!val.is_boolean()) {
                addError("V-ATTR-2", file, ptr,
                         "expected bool attribute value, got " + jsonTypeName(val));
                return false;
            }
            out_val = expr::EvalValue::boolean(val.get<bool>());
            return true;
        }
        case expr::AttrType::String: {
            if (!val.is_string()) {
                addError("V-ATTR-2", file, ptr,
                         "expected string attribute value, got " + jsonTypeName(val));
                return false;
            }
            out_val = expr::EvalValue::string(val.get<std::string>());
            return true;
        }
    }
    return false;
}

bool PackageLoader::validateEntityAttrs(
    const std::string& entity_kind,
    const std::string& decl_path_prefix,
    const std::unordered_map<std::string, AttributeDecl>& declared_attrs,
    const std::unordered_set<std::string>& failed_attrs_for_kind,
    const json& attrs_json,
    const std::string& file,
    const std::string& ptr,
    std::unordered_map<std::string, expr::EvalValue>& out_attrs,
    std::string& out_cascade_root) {
    if (!attrs_json.is_object()) {
        addError("V-STRUCT-2", file, ptr,
                 "expected object for 'attrs', got " + jsonTypeName(attrs_json));
        return false;
    }
    bool ok = true;
    std::vector<std::string> candidates;
    bool candidates_built = false;
    auto ensureCandidates = [&]() -> const std::vector<std::string>& {
        if (!candidates_built) {
            candidates_built = true;
            candidates.reserve(declared_attrs.size());
            for (const auto& [k, _] : declared_attrs) {
                candidates.push_back(k);
            }
            std::sort(candidates.begin(), candidates.end());
        }
        return candidates;
    };

    for (auto it = attrs_json.begin(); it != attrs_json.end(); ++it) {
        const std::string& attr_name = it.key();
        if (attr_name == "notes" && it.value().is_string()) {
            continue;
        }
        auto decl_it = declared_attrs.find(attr_name);
        if (decl_it == declared_attrs.end()) {
            if (failed_attrs_for_kind.count(attr_name)) {
                setCause(out_cascade_root, "attribute:" + entity_kind + "." + attr_name);
                ok = false;
                continue;
            }
            // V-ATTR-1: include "did you mean" and ready-to-paste declaration snippet (§9.2)
            std::string inferred_type = "number";
            std::string inferred_def = "0";
            if (it.value().is_boolean()) {
                inferred_type = "bool";
                inferred_def = "false";
            } else if (it.value().is_string()) {
                inferred_type = "string";
                inferred_def = "\"\"";
            }
            std::string msg = "undeclared " + entity_kind + " attribute '" + attr_name + "' (";
            auto sug = expr::findBestSuggestion(attr_name, ensureCandidates(), &m_suggestionBudget);
            if (sug.has_value()) {
                msg += "did you mean '" + *sug + "'? Or ";
            }
            msg += "declare it under " + decl_path_prefix + ": \"" + attr_name +
                   "\": { \"type\": \"" + inferred_type + "\", \"default\": " + inferred_def + " })";
            addError("V-ATTR-1", file, ptr + "/" + attr_name, std::move(msg), 0, 0, attr_name);
            ok = false;
            continue;
        }

        expr::EvalValue eval_val;
        if (!parseTypedAttrValue(decl_it->second.type, it.value(), file, ptr + "/" + attr_name, eval_val)) {
            ok = false;
            continue;
        }
        out_attrs[attr_name] = std::move(eval_val);
    }
    return ok;
}

// ========================================================================
// Stage 2: Resources (§2.6)
// ========================================================================

void PackageLoader::runStage2() {
    static const std::vector<std::string> kResourceKeys = {
        "attrs", "id", "kind", "name", "notes", "raw", "tags"
    };
    std::unordered_map<std::string, size_t> first_seen_res;
    first_seen_res.reserve(m_rawResources.size());
    m_pkg.resources.reserve(m_rawResources.size());
    m_pkg.resource_index.reserve(m_rawResources.size());

    for (size_t raw_idx = 0; raw_idx < m_rawResources.size(); ++raw_idx) {
        const RawArrayItem& item = m_rawResources[raw_idx];
        if (!item.value.is_object()) {
            addError("V-STRUCT-2", item.file, item.json_pointer,
                     "expected object for resource, got " + jsonTypeName(item.value));
            continue;
        }
        const json& rj = item.value;
        const size_t errors_before = m_report.errors.size();

        // Single pass over ordered_json keys: extract field pointers + collect unknown keys.
        const json* j_id = nullptr;
        const json* j_name = nullptr;
        const json* j_kind = nullptr;
        const json* j_tags = nullptr;
        const json* j_attrs = nullptr;
        const json* j_raw = nullptr;
        const json* j_notes = nullptr;
        std::vector<std::string_view> unknown_keys;

        for (auto it = rj.begin(); it != rj.end(); ++it) {
            const std::string& k = it.key();
            if (k == "id") {
                j_id = &it.value();
            } else if (k == "name") {
                j_name = &it.value();
            } else if (k == "kind") {
                j_kind = &it.value();
            } else if (k == "tags") {
                j_tags = &it.value();
            } else if (k == "attrs") {
                j_attrs = &it.value();
            } else if (k == "raw") {
                j_raw = &it.value();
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
        LazyEntityScope entity_scope(m_currentEntityPrefix, m_currentEntityId, "resource:", scope_id);

        bool ok = true;
        for (std::string_view uk : unknown_keys) {
            std::string kstr(uk);
            std::string ptr = (item.json_pointer == "/") ? ("/" + kstr) : (item.json_pointer + "/" + kstr);
            addError("V-STRUCT-1", item.file, ptr, formatUnknownFieldMessage(kstr, kResourceKeys), 0, 0, kstr);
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
            addError("V-ID-1", item.file, item.json_pointer + "/id", "missing required resource 'id'");
            ok = false;
        } else if (!j_id->is_string()) {
            addError("V-STRUCT-2", item.file, item.json_pointer + "/id",
                     "expected string for resource 'id', got " + jsonTypeName(*j_id));
            ok = false;
        } else {
            id = j_id->get_ref<const std::string&>();
            if (!expr::isValidSlugId(id)) {
                addError("V-ID-1", item.file, item.json_pointer + "/id",
                         "invalid id '" + id + "' (must match [a-z0-9_-]+)", 0, 0, id);
                ok = false;
            }
        }

        if (!id.empty()) {
            auto [seen_it, inserted] = first_seen_res.emplace(id, raw_idx);
            if (!inserted) {
                const RawArrayItem& first = m_rawResources[seen_it->second];
                addError("V-ID-2", item.file, item.json_pointer + "/id",
                         "duplicate resource id '" + id + "' (first defined at " +
                             first.file + ": " + first.json_pointer + ")",
                         0, 0, id);
                markDropped("resources", id);
                continue;
            }
        }

        Resource res;
        res.id = id;
        res.name = id;

        if (j_name != nullptr) {
            if (!j_name->is_string()) {
                addError("V-STRUCT-2", item.file, item.json_pointer + "/name",
                         "expected string for 'name', got " + jsonTypeName(*j_name));
                ok = false;
            } else {
                res.name = j_name->get_ref<const std::string&>();
            }
        }

        if (j_kind != nullptr) {
            if (!j_kind->is_string()) {
                addError("V-STRUCT-2", item.file, item.json_pointer + "/kind",
                         "expected string for 'kind', got " + jsonTypeName(*j_kind));
                ok = false;
            } else {
                res.kind = j_kind->get_ref<const std::string&>();
            }
        }

        if (m_pkg.findResourceKind(res.kind) == nullptr) {
            if (m_failedResourceKinds.count(res.kind)) {
                setCause(cascade_root, "resource_kind:" + res.kind);
                ok = false;
            } else {
                addError("V-REF-5", item.file, item.json_pointer + "/kind",
                         "unknown resource kind '" + res.kind + "'", 0, 0, res.kind);
                ok = false;
            }
        }

        if (j_tags != nullptr) {
            if (!j_tags->is_array()) {
                addError("V-STRUCT-2", item.file, item.json_pointer + "/tags",
                         "expected array for 'tags', got " + jsonTypeName(*j_tags));
                ok = false;
            } else {
                res.tags.reserve(j_tags->size());
                for (size_t ti = 0; ti < j_tags->size(); ++ti) {
                    const json& tj = (*j_tags)[ti];
                    if (!tj.is_string()) {
                        addError("V-STRUCT-2", item.file,
                                 item.json_pointer + "/tags/" + std::to_string(ti),
                                 "expected string tag, got " + jsonTypeName(tj));
                        ok = false;
                    } else {
                        const std::string& tag_str = tj.get_ref<const std::string&>();
                        if (!expr::isValidSlugId(tag_str)) {
                            addError("V-ID-1", item.file,
                                     item.json_pointer + "/tags/" + std::to_string(ti),
                                     "invalid tag '" + tag_str + "' (must match [a-z0-9_-]+)",
                                     0, 0, tag_str);
                            ok = false;
                        } else {
                            if (res.tag_set.insert(tag_str).second) {
                                res.tags.push_back(tag_str);
                            }
                        }
                    }
                }
            }
        }

        if (j_raw != nullptr) {
            if (!j_raw->is_boolean()) {
                addError("V-STRUCT-2", item.file, item.json_pointer + "/raw",
                         "expected bool for 'raw', got " + jsonTypeName(*j_raw));
                ok = false;
            } else {
                res.raw = j_raw->get<bool>();
            }
        }

        if (j_attrs != nullptr) {
            if (!validateEntityAttrs(
                    "resource", "/attributes/resource",
                    m_pkg.attributes["resource"], m_failedAttrs["resource"],
                    *j_attrs, item.file, item.json_pointer + "/attrs",
                    res.attrs, cascade_root)) {
                ok = false;
            }
        }

        if (ok && cascade_root.empty() && !res.id.empty()) {
            m_pkg.resource_index[res.id] = m_pkg.resources.size();
            m_pkg.resources.push_back(std::move(res));
        } else {
            const bool is_pure_cascade = !cascade_root.empty() && m_report.errors.size() == errors_before;
            if (is_pure_cascade && !id.empty()) {
                recordCascadeDrop("resource", id, cascade_root);
            }
            const std::string eff_root = is_pure_cascade
                ? resolveDropRoot(cascade_root)
                : (id.empty() ? std::string{} : ("resource:" + id));
            for (const auto& t : res.tags) {
                m_tagsOfFailedResources.insert(t);
                if (!eff_root.empty()) {
                    m_failedTagCause.emplace(t, eff_root);
                }
            }
            if (!id.empty()) {
                m_failedResources.insert(id);
                markDropped("resources", id);
            }
        }
    }

    // Parse standalone UI icon assets (`ui_icons`: icons/ui/<id>.png)
    static const std::vector<std::string> kUiIconKeys = {"id", "notes"};
    std::unordered_map<std::string, std::pair<std::string, std::string>> first_seen_ui_icon;
    for (const auto& item : m_rawUiIcons) {
        const json& uj = item.value;
        UiIconDef udef;
        bool ok = true;
        if (uj.is_string()) {
            udef.id = uj.get<std::string>();
        } else if (uj.is_object()) {
            if (!checkAllowedKeys(uj, item.file, item.json_pointer, kUiIconKeys)) {
                ok = false;
            }
            if (!uj.contains("id")) {
                addError("V-ID-1", item.file, item.json_pointer + "/id",
                         "missing required ui_icon 'id'");
                ok = false;
            } else if (!uj["id"].is_string()) {
                addError("V-STRUCT-2", item.file, item.json_pointer + "/id",
                         "expected string for ui_icon 'id', got " + jsonTypeName(uj["id"]));
                ok = false;
            } else {
                udef.id = uj["id"].get<std::string>();
            }
            if (uj.contains("notes") && uj["notes"].is_string()) {
                udef.notes = uj["notes"].get<std::string>();
            }
        } else {
            addError("V-STRUCT-2", item.file, item.json_pointer,
                     "expected string or object for ui_icon, got " + jsonTypeName(uj));
            markDropped("ui_icons", std::to_string(item.index_in_file));
            continue;
        }

        if (ok) {
            const std::string id_ptr = uj.is_object() ? (item.json_pointer + "/id") : item.json_pointer;
            if (!expr::isValidSlugId(udef.id)) {
                addError("V-ID-1", item.file, id_ptr,
                         "invalid ui_icon id '" + udef.id + "' (must match [a-z0-9_-]+)",
                         0, 0, udef.id);
                ok = false;
            } else if (auto it = first_seen_ui_icon.find(udef.id); it != first_seen_ui_icon.end()) {
                addError("V-ID-2", item.file, id_ptr,
                         "duplicate ui_icon id '" + udef.id + "' (first defined at " +
                             it->second.first + ": " + it->second.second + ")",
                         0, 0, udef.id);
                ok = false;
            } else {
                first_seen_ui_icon.emplace(udef.id, std::make_pair(item.file, id_ptr));
            }
        }

        if (ok && !udef.id.empty()) {
            m_pkg.ui_icon_index[udef.id] = m_pkg.ui_icons.size();
            m_pkg.ui_icons.push_back(std::move(udef));
        } else {
            markDropped("ui_icons", udef.id.empty() ? std::to_string(item.index_in_file) : udef.id);
        }
    }

    // Parse optional project migration ID aliases (old_id or rec@/mac@/res@old_id -> new_id)
    for (const std::string& alias_key : m_idAliasOrder) {
        const RawEntry& raw = m_rawIdAliases.at(alias_key);
        if (!raw.value.is_string()) {
            addError("V-STRUCT-2", raw.file, raw.json_pointer,
                     "expected string target for id_alias '" + alias_key + "', got " +
                         jsonTypeName(raw.value));
            markDropped("id_aliases", alias_key);
            continue;
        }
        const std::string target = raw.value.get<std::string>();
        if (target.empty()) {
            addError("V-ID-1", raw.file, raw.json_pointer,
                     "id_alias '" + alias_key + "' target must not be empty");
            markDropped("id_aliases", alias_key);
            continue;
        }
        m_pkg.id_aliases[alias_key] = target;
    }
}

// ========================================================================
// Stage 3: Option Sets & Tables (§3.3, §3.4)
// ========================================================================

void PackageLoader::runStage3() {
    static const std::vector<std::string> kOptionSetKeys = {"attrs", "notes", "options"};
    static const std::vector<std::string> kOptionKeys = {
        "attrs", "badge_color", "badge_label", "key", "label", "notes", "tooltip"
    };

    // 1. Option sets
    for (const std::string& set_id : m_optionSetOrder) {
        EntityScope entity_scope(m_currentEntity, "option_set:" + set_id);
        const RawEntry& raw = m_rawOptionSets.at(set_id);
        bool ok = true;
        if (!expr::isValidSlugId(set_id)) {
            addError("V-ID-1", raw.file, raw.json_pointer,
                     "invalid option_set id '" + set_id + "' (must match [a-z0-9_-]+)", 0, 0, set_id);
            ok = false;
        }
        if (!raw.value.is_object()) {
            addError("V-STRUCT-2", raw.file, raw.json_pointer,
                     "expected object for option_set, got " + jsonTypeName(raw.value));
            m_failedOptionSets.insert(set_id);
            markDropped("option_sets", set_id);
            continue;
        }

        if (!checkAllowedKeys(raw.value, raw.file, raw.json_pointer, kOptionSetKeys)) {
            ok = false;
        }

        OptionSet oset;
        oset.id = set_id;
        std::unordered_set<std::string> failed_opt_attrs;

        if (raw.value.contains("attrs")) {
            const json& attrs_j = raw.value["attrs"];
            std::string attrs_ptr = raw.json_pointer + "/attrs";
            if (!attrs_j.is_object()) {
                addError("V-STRUCT-2", raw.file, attrs_ptr,
                         "expected object for option_set 'attrs', got " + jsonTypeName(attrs_j));
                ok = false;
            } else {
                for (auto it = attrs_j.begin(); it != attrs_j.end(); ++it) {
                    const std::string& aname = it.key();
                    if (aname == "notes" && it.value().is_string()) continue;
                    AttributeDecl decl;
                    if (validateAttributeDeclaration(
                            "option", aname, it.value(), raw.file, attrs_ptr + "/" + aname, decl)) {
                        oset.attrs[aname] = std::move(decl);
                    } else {
                        failed_opt_attrs.insert(aname);
                        ok = false;
                    }
                }
            }
        }

        if (!raw.value.contains("options")) {
            addError("V-STRUCT-2", raw.file, raw.json_pointer + "/options",
                     "option_set requires 'options' array");
            ok = false;
        } else if (!raw.value["options"].is_array()) {
            addError("V-STRUCT-2", raw.file, raw.json_pointer + "/options",
                     "expected array for 'options', got " + jsonTypeName(raw.value["options"]));
            ok = false;
        } else {
            const json& opts_arr = raw.value["options"];
            if (opts_arr.empty()) {
                addError("V-PAR-3", raw.file, raw.json_pointer + "/options",
                         "option_set '" + set_id + "' must contain at least one option");
                ok = false;
            }
            for (size_t oi = 0; oi < opts_arr.size(); ++oi) {
                const json& oj = opts_arr[oi];
                std::string opt_ptr = raw.json_pointer + "/options/" + std::to_string(oi);
                if (!oj.is_object()) {
                    addError("V-STRUCT-2", raw.file, opt_ptr,
                             "expected object for option, got " + jsonTypeName(oj));
                    ok = false;
                    continue;
                }
                if (!checkAllowedKeys(oj, raw.file, opt_ptr, kOptionKeys)) {
                    ok = false;
                }
                OptionDef opt;
                if (!oj.contains("key")) {
                    addError("V-ID-1", raw.file, opt_ptr + "/key", "missing required option 'key'");
                    ok = false;
                } else if (!oj["key"].is_string()) {
                    addError("V-STRUCT-2", raw.file, opt_ptr + "/key",
                             "expected string for option 'key', got " + jsonTypeName(oj["key"]));
                    ok = false;
                } else {
                    opt.key = oj["key"].get<std::string>();
                    if (!expr::isValidSlugId(opt.key)) {
                        addError("V-ID-1", raw.file, opt_ptr + "/key",
                                 "invalid option key '" + opt.key + "' (must match [a-z0-9_-]+)");
                        ok = false;
                    } else if (oset.option_index_by_key.count(opt.key)) {
                        addError("V-PAR-3", raw.file, opt_ptr + "/key",
                                 "duplicate option key '" + opt.key + "' in option_set '" + set_id + "'");
                        ok = false;
                    }
                }

                opt.label = opt.key;
                if (oj.contains("label")) {
                    if (!oj["label"].is_string()) {
                        addError("V-STRUCT-2", raw.file, opt_ptr + "/label",
                                 "expected string for 'label', got " + jsonTypeName(oj["label"]));
                        ok = false;
                    } else {
                        opt.label = oj["label"].get<std::string>();
                    }
                }
                if (oj.contains("tooltip")) {
                    if (!oj["tooltip"].is_string()) {
                        addError("V-STRUCT-2", raw.file, opt_ptr + "/tooltip",
                                 "expected string for 'tooltip', got " + jsonTypeName(oj["tooltip"]));
                        ok = false;
                    } else {
                        opt.tooltip = oj["tooltip"].get<std::string>();
                    }
                }
                if (oj.contains("badge_color")) {
                    if (!oj["badge_color"].is_string()) {
                        addError("V-STRUCT-2", raw.file, opt_ptr + "/badge_color",
                                 "expected string for 'badge_color', got " + jsonTypeName(oj["badge_color"]));
                        ok = false;
                    } else {
                        std::string bcol = oj["badge_color"].get<std::string>();
                        if (!isValidHexColor(bcol)) {
                            addError("V-UI-2", raw.file, opt_ptr + "/badge_color",
                                     "invalid hex color '" + bcol + "' (expected '#RRGGBB')",
                                     0, 0, bcol);
                            ok = false;
                        } else {
                            opt.badge_color = std::move(bcol);
                        }
                    }
                }
                if (oj.contains("badge_label")) {
                    if (!oj["badge_label"].is_string()) {
                        addError("V-STRUCT-2", raw.file, opt_ptr + "/badge_label",
                                 "expected string for 'badge_label', got " + jsonTypeName(oj["badge_label"]));
                        ok = false;
                    } else {
                        opt.badge_label = oj["badge_label"].get<std::string>();
                    }
                }

                if (oj.contains("attrs")) {
                    std::string opt_cascade;
                    if (!validateEntityAttrs(
                            "option", "/option_sets/" + set_id + "/attrs",
                            oset.attrs, failed_opt_attrs,
                            oj["attrs"], raw.file, opt_ptr + "/attrs",
                            opt.attrs, opt_cascade)) {
                        ok = false;
                    }
                }

                if (!opt.key.empty() && !oset.option_index_by_key.count(opt.key)) {
                    oset.option_index_by_key[opt.key] = oset.options.size();
                    oset.options.push_back(std::move(opt));
                }
            }
        }

        if (ok) {
            m_pkg.option_set_index[set_id] = m_pkg.option_sets.size();
            m_pkg.option_sets.push_back(std::move(oset));
        } else {
            m_failedOptionSets.insert(set_id);
            markDropped("option_sets", set_id);
        }
    }

    // 2. Tables
    for (const std::string& tbl_id : m_tableOrder) {
        EntityScope entity_scope(m_currentEntity, "table:" + tbl_id);
        const RawEntry& raw = m_rawTables.at(tbl_id);
        bool ok = true;
        if (!expr::isValidSlugId(tbl_id)) {
            addError("V-ID-1", raw.file, raw.json_pointer,
                     "invalid table id '" + tbl_id + "' (must match [a-z0-9_-]+)", 0, 0, tbl_id);
            ok = false;
        }

        TableDef tbl;
        tbl.id = tbl_id;

        if (raw.value.is_array()) {
            tbl.kind = expr::TableKind::Array;
            if (raw.value.empty()) {
                addError("V-TBL-1", raw.file, raw.json_pointer,
                         "array table '" + tbl_id + "' cannot be empty");
                ok = false;
            }
            for (size_t i = 0; i < raw.value.size(); ++i) {
                const json& elem = raw.value[i];
                std::string eptr = raw.json_pointer + "/" + std::to_string(i);
                if (!elem.is_number()) {
                    addError("V-TBL-1", raw.file, eptr,
                             "table values must be finite numbers, got " + jsonTypeName(elem));
                    ok = false;
                } else {
                    double d = elem.get<double>();
                    if (!std::isfinite(d)) {
                        addError("V-TBL-1", raw.file, eptr, "table values must be finite numbers");
                        ok = false;
                    } else {
                        tbl.array_values.push_back(expr::normalizeZero(d));
                    }
                }
            }
        } else if (raw.value.is_object()) {
            tbl.kind = expr::TableKind::Object;
            if (raw.value.empty()) {
                addError("V-TBL-1", raw.file, raw.json_pointer,
                         "object table '" + tbl_id + "' cannot be empty");
                ok = false;
            }
            for (auto it = raw.value.begin(); it != raw.value.end(); ++it) {
                const std::string& k = it.key();
                const json& elem = it.value();
                std::string eptr = raw.json_pointer + "/" + k;
                if (!elem.is_number()) {
                    addError("V-TBL-1", raw.file, eptr,
                             "table values must be finite numbers, got " + jsonTypeName(elem));
                    ok = false;
                } else {
                    double d = elem.get<double>();
                    if (!std::isfinite(d)) {
                        addError("V-TBL-1", raw.file, eptr, "table values must be finite numbers");
                        ok = false;
                    } else {
                        tbl.object_values[k] = expr::normalizeZero(d);
                    }
                }
            }
        } else {
            addError("V-TBL-1", raw.file, raw.json_pointer,
                     "table '" + tbl_id + "' must be a non-empty array or object, got " +
                         jsonTypeName(raw.value));
            ok = false;
        }

        if (ok) {
            m_pkg.table_index[tbl_id] = m_pkg.tables.size();
            m_pkg.tables.push_back(std::move(tbl));
        } else {
            m_failedTables.insert(tbl_id);
            markDropped("tables", tbl_id);
        }
    }
}

// ========================================================================
// Stage 4: Parameters & Globals (§3.1, §3.2)
// ========================================================================

bool PackageLoader::validateParamStructure(
    const std::string& id,
    const RawEntry& raw,
    bool is_global,
    ParameterDef& out_def,
    std::string& out_cascade_root) {
    EntityScope entity_scope(m_currentEntity, std::string(is_global ? "global:" : "parameter:") + id);
    const char* drop_kind = is_global ? "globals" : "parameters";
    bool ok = true;

    if (!expr::isValidIdentifierId(id) || expr::isReservedIdentifier(id)) {
        addError("V-ID-1", raw.file, raw.json_pointer,
                 std::string("invalid ") + (is_global ? "global" : "parameter") + " id '" + id +
                     "' (must match [a-z_][a-z0-9_]* and not be a reserved name)", 0, 0, id);
        ok = false;
    }

    if (!raw.value.is_object()) {
        addError("V-STRUCT-2", raw.file, raw.json_pointer,
                 "expected object, got " + jsonTypeName(raw.value));
        return false;
    }

    const json& pj = raw.value;
    static const std::vector<std::string> kParamKeys = {
        "allow_empty", "allow_none", "allowed_if", "count", "default", "label",
        "max", "min", "notes", "option_set", "resources", "step", "tag",
        "tooltip", "type", "ui", "unit", "visible_if"
    };
    if (!checkAllowedKeys(pj, raw.file, raw.json_pointer, kParamKeys)) {
        ok = false;
    }

    out_def.id = id;
    out_def.label = id;
    if (pj.contains("label")) {
        if (!pj["label"].is_string()) {
            addError("V-STRUCT-2", raw.file, raw.json_pointer + "/label",
                     "expected string for 'label', got " + jsonTypeName(pj["label"]));
            ok = false;
        } else {
            out_def.label = pj["label"].get<std::string>();
        }
    }
    if (pj.contains("tooltip")) {
        if (!pj["tooltip"].is_string()) {
            addError("V-STRUCT-2", raw.file, raw.json_pointer + "/tooltip",
                     "expected string for 'tooltip', got " + jsonTypeName(pj["tooltip"]));
            ok = false;
        } else {
            out_def.tooltip = pj["tooltip"].get<std::string>();
        }
    }

    if (!pj.contains("type")) {
        addError("V-PAR-1", raw.file, raw.json_pointer + "/type", "missing required 'type'");
        return false;
    }
    if (!pj["type"].is_string()) {
        addError("V-STRUCT-2", raw.file, raw.json_pointer + "/type",
                 "expected string for 'type', got " + jsonTypeName(pj["type"]));
        return false;
    }
    std::string t_str = pj["type"].get<std::string>();
    if (t_str == "number") {
        out_def.type = ParameterType::Number;
    } else if (t_str == "int") {
        out_def.type = ParameterType::Int;
    } else if (t_str == "bool") {
        out_def.type = ParameterType::Bool;
    } else if (t_str == "enum") {
        out_def.type = ParameterType::Enum;
    } else if (t_str == "resource_choice") {
        out_def.type = ParameterType::ResourceChoice;
    } else if (t_str == "slots") {
        out_def.type = ParameterType::Slots;
    } else {
        addError("V-PAR-1", raw.file, raw.json_pointer + "/type",
                 "unknown parameter type '" + t_str + "'");
        return false;
    }

    // V-PAR-4: Check field applicability for the parameter's type
    const bool is_num_or_int = (out_def.type == ParameterType::Number ||
                                out_def.type == ParameterType::Int);
    const bool is_enum_or_slots = (out_def.type == ParameterType::Enum ||
                                   out_def.type == ParameterType::Slots);
    const bool is_enum_or_res = (out_def.type == ParameterType::Enum ||
                                 out_def.type == ParameterType::ResourceChoice);
    const bool is_choice_like = (out_def.type == ParameterType::Enum ||
                                 out_def.type == ParameterType::Slots ||
                                 out_def.type == ParameterType::ResourceChoice);

    auto forbidFieldIf = [&](bool forbidden, const char* field, const char* valid_for) {
        if (forbidden && pj.contains(field)) {
            addError("V-PAR-4", raw.file, raw.json_pointer + "/" + field,
                     std::string("'") + field + "' only applies to " + valid_for);
            ok = false;
        }
    };

    forbidFieldIf(!is_num_or_int, "min", "types 'number' and 'int'");
    forbidFieldIf(!is_num_or_int, "max", "types 'number' and 'int'");
    forbidFieldIf(!is_num_or_int, "step", "types 'number' and 'int'");
    forbidFieldIf(!is_num_or_int, "unit", "types 'number' and 'int'");
    forbidFieldIf(!is_enum_or_slots, "option_set", "types 'enum' and 'slots'");
    forbidFieldIf(!is_choice_like, "allowed_if", "types 'enum', 'slots', and 'resource_choice'");
    forbidFieldIf(out_def.type != ParameterType::ResourceChoice, "resources", "type 'resource_choice'");
    forbidFieldIf(out_def.type != ParameterType::ResourceChoice, "tag", "type 'resource_choice'");
    forbidFieldIf(!is_enum_or_res, "allow_none", "types 'enum' and 'resource_choice'");
    forbidFieldIf(out_def.type != ParameterType::Slots, "count", "type 'slots'");
    forbidFieldIf(out_def.type != ParameterType::Slots, "allow_empty", "type 'slots'");

    auto parseScalarOrExprField = [&](const char* field, ScalarOrExpr& out_se) {
        if (!pj.contains(field)) return;
        const json& fj = pj[field];
        std::string fptr = raw.json_pointer + "/" + field;
        if (fj.is_number()) {
            double d = fj.get<double>();
            if (!std::isfinite(d)) {
                addError("V-PAR-2", raw.file, fptr, std::string(field) + " must be finite");
                ok = false;
                return;
            }
            out_se.is_present = true;
            out_se.is_literal = true;
            out_se.literal_value = expr::normalizeZero(d);
        } else if (fj.is_string()) {
            out_se.is_present = true;
            out_se.is_literal = false;
            out_se.expr_src = fj.get<std::string>();
            // Check if string is actually a plain number literal (e.g. "min": "1", "max": "250")
            expr::ParseResult pr = expr::parse(out_se.expr_src);
            if (pr.ok && pr.root != nullptr) {
                if (pr.root->kind == expr::AstKind::NumberLit) {
                    out_se.is_literal = true;
                    out_se.literal_value = pr.root->number_value;
                } else if (pr.root->kind == expr::AstKind::UnaryOp &&
                           pr.root->unary_op == expr::UnaryOpKind::Negate &&
                           pr.root->left != nullptr &&
                           pr.root->left->kind == expr::AstKind::NumberLit) {
                    out_se.is_literal = true;
                    out_se.literal_value = expr::normalizeZero(-pr.root->left->number_value);
                }
            }
        } else {
            addError("V-STRUCT-2", raw.file, fptr,
                     std::string("expected number or expression string for '") + field +
                         "', got " + jsonTypeName(fj));
            ok = false;
        }
    };

    auto parseBoolOrExprField = [&](const char* field, BoolOrExpr& out_be) {
        if (!pj.contains(field)) return;
        const json& fj = pj[field];
        std::string fptr = raw.json_pointer + "/" + field;
        if (fj.is_boolean()) {
            out_be.is_present = true;
            out_be.is_literal = true;
            out_be.literal_value = fj.get<bool>();
        } else if (fj.is_string()) {
            out_be.is_present = true;
            out_be.is_literal = false;
            out_be.expr_src = fj.get<std::string>();
            if (out_be.expr_src == "true") {
                out_be.is_literal = true;
                out_be.literal_value = true;
            } else if (out_be.expr_src == "false") {
                out_be.is_literal = true;
                out_be.literal_value = false;
            }
        } else {
            addError("V-STRUCT-2", raw.file, fptr,
                     std::string("expected bool or expression string for '") + field +
                         "', got " + jsonTypeName(fj));
            ok = false;
        }
    };

    parseBoolOrExprField("visible_if", out_def.visible_if);
    if (is_choice_like) {
        parseBoolOrExprField("allowed_if", out_def.allowed_if);
    }

    // Type-specific validation
    if (is_num_or_int) {
        parseScalarOrExprField("min", out_def.min);
        parseScalarOrExprField("max", out_def.max);

        if (pj.contains("unit")) {
            if (!pj["unit"].is_string()) {
                addError("V-STRUCT-2", raw.file, raw.json_pointer + "/unit",
                         "expected string for 'unit', got " + jsonTypeName(pj["unit"]));
                ok = false;
            } else {
                out_def.unit = pj["unit"].get<std::string>();
            }
        }

        if (pj.contains("step")) {
            if (!pj["step"].is_number()) {
                addError("V-STRUCT-2", raw.file, raw.json_pointer + "/step",
                         "expected number for 'step', got " + jsonTypeName(pj["step"]));
                ok = false;
            } else {
                double st = pj["step"].get<double>();
                if (!std::isfinite(st) || st <= 0.0) {
                    addError("V-PAR-2", raw.file, raw.json_pointer + "/step",
                             "step must be > 0");
                    ok = false;
                } else if (out_def.type == ParameterType::Int && std::floor(st) != st) {
                    addError("V-PAR-2", raw.file, raw.json_pointer + "/step",
                             "int parameter requires an integer step");
                    ok = false;
                } else {
                    out_def.step = st;
                    out_def.has_step = true;
                }
            }
        }

        if (out_def.min.is_present && out_def.min.is_literal &&
            out_def.max.is_present && out_def.max.is_literal) {
            if (out_def.min.literal_value > out_def.max.literal_value) {
                addError("V-PAR-2", raw.file, raw.json_pointer + "/min",
                         "literal min exceeds literal max");
                ok = false;
            }
        }

        if (!pj.contains("default")) {
            addError("V-PAR-1", raw.file, raw.json_pointer + "/default",
                     "required for type '" + t_str + "'");
            ok = false;
        } else if (!pj["default"].is_number()) {
            addError("V-PAR-1", raw.file, raw.json_pointer + "/default",
                     "default for type '" + t_str + "' must be a number, got " +
                         jsonTypeName(pj["default"]));
            ok = false;
        } else {
            double def_v = pj["default"].get<double>();
            if (!std::isfinite(def_v)) {
                addError("V-PAR-1", raw.file, raw.json_pointer + "/default",
                         "default must be finite");
                ok = false;
            } else if (out_def.type == ParameterType::Int && std::floor(def_v) != def_v) {
                addError("V-PAR-2", raw.file, raw.json_pointer + "/default",
                         "int parameter default must be an integer");
                ok = false;
            } else {
                if (out_def.min.is_present && out_def.min.is_literal &&
                    def_v < out_def.min.literal_value) {
                    addError("V-PAR-2", raw.file, raw.json_pointer + "/default",
                             "default is below literal min");
                    ok = false;
                }
                if (out_def.max.is_present && out_def.max.is_literal &&
                    def_v > out_def.max.literal_value) {
                    addError("V-PAR-2", raw.file, raw.json_pointer + "/default",
                             "default exceeds literal max");
                    ok = false;
                }
                out_def.has_default = true;
                out_def.default_value = ParamValue::number(def_v);
            }
        }
    } else if (out_def.type == ParameterType::Bool) {
        if (!pj.contains("default")) {
            addError("V-PAR-1", raw.file, raw.json_pointer + "/default",
                     "required for type 'bool'");
            ok = false;
        } else if (!pj["default"].is_boolean()) {
            addError("V-PAR-1", raw.file, raw.json_pointer + "/default",
                     "default for type 'bool' must be bool, got " + jsonTypeName(pj["default"]));
            ok = false;
        } else {
            out_def.has_default = true;
            out_def.default_value = ParamValue::boolean(pj["default"].get<bool>());
        }
    } else if (out_def.type == ParameterType::Enum) {
        if (pj.contains("allow_none")) {
            if (!pj["allow_none"].is_boolean()) {
                addError("V-STRUCT-2", raw.file, raw.json_pointer + "/allow_none",
                         "expected bool for 'allow_none', got " + jsonTypeName(pj["allow_none"]));
                ok = false;
            } else {
                out_def.allow_none = pj["allow_none"].get<bool>();
            }
        }

        const OptionSet* oset = nullptr;
        if (!pj.contains("option_set") || !pj["option_set"].is_string()) {
            addError("V-REF-5", raw.file, raw.json_pointer + "/option_set",
                     "enum parameter requires 'option_set'");
            ok = false;
        } else {
            out_def.option_set = pj["option_set"].get<std::string>();
            oset = m_pkg.findOptionSet(out_def.option_set);
            if (oset == nullptr) {
                if (m_failedOptionSets.count(out_def.option_set)) {
                    setCause(out_cascade_root, "option_set:" + out_def.option_set);
                    ok = false;
                } else {
                    addError("V-REF-5", raw.file, raw.json_pointer + "/option_set",
                             "unknown option_set '" + out_def.option_set + "'", 0, 0, out_def.option_set);
                    ok = false;
                }
            } else {
                m_usedOptionSets.insert(out_def.option_set);
            }
        }

        if (pj.contains("default")) {
            const json& def_j = pj["default"];
            if (def_j.is_null()) {
                if (!out_def.allow_none) {
                    addError("V-PAR-1", raw.file, raw.json_pointer + "/default",
                             "default cannot be null when allow_none is false");
                    ok = false;
                } else {
                    out_def.has_default = true;
                    out_def.default_value = ParamValue::null();
                }
            } else if (def_j.is_string()) {
                std::string def_key = def_j.get<std::string>();
                if (oset != nullptr && oset->findOption(def_key) == nullptr) {
                    addError("V-PAR-3", raw.file, raw.json_pointer + "/default",
                             "'" + def_key + "' is not an option of '" + out_def.option_set + "'");
                    ok = false;
                } else {
                    out_def.has_default = true;
                    out_def.default_value = ParamValue::string(def_key);
                }
            } else {
                addError("V-PAR-1", raw.file, raw.json_pointer + "/default",
                         "default for type 'enum' must be string or null, got " + jsonTypeName(def_j));
                ok = false;
            }
        }
    } else if (out_def.type == ParameterType::ResourceChoice) {
        if (pj.contains("allow_none")) {
            if (!pj["allow_none"].is_boolean()) {
                addError("V-STRUCT-2", raw.file, raw.json_pointer + "/allow_none",
                         "expected bool for 'allow_none', got " + jsonTypeName(pj["allow_none"]));
                ok = false;
            } else {
                out_def.allow_none = pj["allow_none"].get<bool>();
            }
        }

        const bool has_res_list = pj.contains("resources");
        const bool has_tag = pj.contains("tag");
        if (has_res_list == has_tag) {
            addError("V-REF-5", raw.file, raw.json_pointer,
                     "resource_choice parameter must specify exactly one of 'resources' or 'tag'");
            ok = false;
        } else if (has_res_list) {
            if (!pj["resources"].is_array()) {
                addError("V-STRUCT-2", raw.file, raw.json_pointer + "/resources",
                         "expected array for 'resources', got " + jsonTypeName(pj["resources"]));
                ok = false;
            } else if (pj["resources"].empty()) {
                addError("V-REF-5", raw.file, raw.json_pointer + "/resources",
                         "resource_choice 'resources' list cannot be empty");
                ok = false;
            } else {
                for (size_t ri = 0; ri < pj["resources"].size(); ++ri) {
                    const json& r_elem = pj["resources"][ri];
                    std::string r_ptr = raw.json_pointer + "/resources/" + std::to_string(ri);
                    if (!r_elem.is_string()) {
                        addError("V-STRUCT-2", raw.file, r_ptr,
                                 "expected resource id string, got " + jsonTypeName(r_elem));
                        ok = false;
                        continue;
                    }
                    std::string r_id = r_elem.get<std::string>();
                    if (m_pkg.findResource(r_id) == nullptr) {
                        if (m_failedResources.count(r_id)) {
                            setCause(out_cascade_root, "resource:" + r_id);
                            ok = false;
                        } else {
                            addError("V-REF-1", raw.file, r_ptr,
                                     "unknown resource '" + r_id + "'", 0, 0, r_id);
                            ok = false;
                        }
                    } else {
                        out_def.resources.push_back(r_id);
                        if (out_def.candidate_resource_set.insert(r_id).second) {
                            out_def.candidate_resources.push_back(r_id);
                        }
                        m_usedResources.insert(r_id);
                    }
                }
            }
        } else if (has_tag) {
            if (!pj["tag"].is_string()) {
                addError("V-STRUCT-2", raw.file, raw.json_pointer + "/tag",
                         "expected string for 'tag', got " + jsonTypeName(pj["tag"]));
                ok = false;
            } else {
                out_def.tag = pj["tag"].get<std::string>();
                if (!expr::isValidSlugId(out_def.tag)) {
                    addError("V-ID-1", raw.file, raw.json_pointer + "/tag",
                             "invalid tag '" + out_def.tag + "' (must match [a-z0-9_-]+)",
                             0, 0, out_def.tag);
                    ok = false;
                } else {
                    for (const auto& res : m_pkg.resources) {
                        if (res.tag_set.count(out_def.tag)) {
                            if (out_def.candidate_resource_set.insert(res.id).second) {
                                out_def.candidate_resources.push_back(res.id);
                            }
                            m_usedResources.insert(res.id);
                        }
                    }
                    if (out_def.candidate_resources.empty()) {
                        if (m_tagsOfFailedResources.count(out_def.tag)) {
                            auto it = m_failedTagCause.find(out_def.tag);
                            setCause(out_cascade_root,
                                     it != m_failedTagCause.end() ? it->second : std::string{});
                            ok = false;
                        } else {
                            addError("V-REF-5", raw.file, raw.json_pointer + "/tag",
                                     "no resource has tag '" + out_def.tag + "'", 0, 0, out_def.tag);
                            ok = false;
                        }
                    }
                }
            }
        }

        if (pj.contains("default")) {
            const json& def_j = pj["default"];
            if (def_j.is_null()) {
                if (!out_def.allow_none) {
                    addError("V-PAR-1", raw.file, raw.json_pointer + "/default",
                             "default cannot be null when allow_none is false");
                    ok = false;
                } else {
                    out_def.has_default = true;
                    out_def.default_value = ParamValue::null();
                }
            } else if (def_j.is_string()) {
                std::string def_res = def_j.get<std::string>();
                if (m_pkg.findResource(def_res) == nullptr) {
                    if (m_failedResources.count(def_res)) {
                        setCause(out_cascade_root, "resource:" + def_res);
                        ok = false;
                    } else {
                        addError("V-REF-1", raw.file, raw.json_pointer + "/default",
                                 "unknown resource '" + def_res + "'", 0, 0, def_res);
                        ok = false;
                    }
                } else if (!out_def.candidate_resources.empty() &&
                           !out_def.hasCandidateResource(def_res)) {
                    addError("V-REF-5", raw.file, raw.json_pointer + "/default",
                             "default resource '" + def_res + "' is not in the candidate set for '" + id + "'");
                    ok = false;
                } else {
                    out_def.has_default = true;
                    out_def.default_value = ParamValue::string(def_res);
                }
            } else {
                addError("V-PAR-1", raw.file, raw.json_pointer + "/default",
                         "default for type 'resource_choice' must be string or null, got " +
                             jsonTypeName(def_j));
                ok = false;
            }
        }
    } else if (out_def.type == ParameterType::Slots) {
        if (pj.contains("allow_empty")) {
            if (!pj["allow_empty"].is_boolean()) {
                addError("V-STRUCT-2", raw.file, raw.json_pointer + "/allow_empty",
                         "expected bool for 'allow_empty', got " + jsonTypeName(pj["allow_empty"]));
                ok = false;
            } else {
                out_def.allow_empty = pj["allow_empty"].get<bool>();
            }
        }

        const OptionSet* oset = nullptr;
        if (!pj.contains("option_set") || !pj["option_set"].is_string()) {
            addError("V-REF-5", raw.file, raw.json_pointer + "/option_set",
                     "slots parameter requires 'option_set'");
            ok = false;
        } else {
            out_def.option_set = pj["option_set"].get<std::string>();
            oset = m_pkg.findOptionSet(out_def.option_set);
            if (oset == nullptr) {
                if (m_failedOptionSets.count(out_def.option_set)) {
                    setCause(out_cascade_root, "option_set:" + out_def.option_set);
                    ok = false;
                } else {
                    addError("V-REF-5", raw.file, raw.json_pointer + "/option_set",
                             "unknown option_set '" + out_def.option_set + "'", 0, 0, out_def.option_set);
                    ok = false;
                }
            } else {
                m_usedOptionSets.insert(out_def.option_set);
            }
        }

        if (!pj.contains("count")) {
            addError("V-PAR-1", raw.file, raw.json_pointer + "/count",
                     "slots parameter requires 'count'");
            ok = false;
        } else {
            parseScalarOrExprField("count", out_def.count);
            if (out_def.count.is_present && out_def.count.is_literal) {
                double c = out_def.count.literal_value;
                if (std::floor(c) != c || c < 0.0 || c > 64.0) {
                    addError("V-PAR-2", raw.file, raw.json_pointer + "/count",
                             "slots count must be an integer in [0, 64]");
                    ok = false;
                }
            }
        }

        if (pj.contains("default")) {
            const json& def_j = pj["default"];
            if (!def_j.is_array()) {
                addError("V-PAR-1", raw.file, raw.json_pointer + "/default",
                         "default for type 'slots' must be an array, got " + jsonTypeName(def_j));
                ok = false;
            } else {
                if (out_def.count.is_present && out_def.count.is_literal &&
                    def_j.size() > static_cast<size_t>(std::llround(out_def.count.literal_value))) {
                    addError("V-PAR-2", raw.file, raw.json_pointer + "/default",
                             "slots default array exceeds literal count");
                    ok = false;
                }
                ParamValue::SlotsArray slots_arr;
                for (size_t si = 0; si < def_j.size(); ++si) {
                    const json& se = def_j[si];
                    std::string sptr = raw.json_pointer + "/default/" + std::to_string(si);
                    if (se.is_null()) {
                        if (!out_def.allow_empty) {
                            addError("V-PAR-3", raw.file, sptr,
                                     "slot default cannot be null when allow_empty is false");
                            ok = false;
                        }
                        slots_arr.push_back(std::nullopt);
                    } else if (se.is_string()) {
                        std::string skey = se.get<std::string>();
                        if (oset != nullptr && oset->findOption(skey) == nullptr) {
                            addError("V-PAR-3", raw.file, sptr,
                                     "'" + skey + "' is not an option of '" + out_def.option_set + "'");
                            ok = false;
                        }
                        slots_arr.push_back(skey);
                    } else {
                        addError("V-PAR-1", raw.file, sptr,
                                 "slots default element must be string or null, got " + jsonTypeName(se));
                        ok = false;
                    }
                }
                out_def.has_default = true;
                out_def.default_value = ParamValue::slots(std::move(slots_arr));
            }
        }
    }

    // UI hints (V-PAR-5 warning on unsuitable widget)
    out_def.ui.widget = defaultWidgetForParameterType(out_def.type);
    if (pj.contains("ui")) {
        const json& uij = pj["ui"];
        std::string ui_ptr = raw.json_pointer + "/ui";
        if (!uij.is_object()) {
            addError("V-STRUCT-2", raw.file, ui_ptr,
                     "expected object for 'ui', got " + jsonTypeName(uij));
            ok = false;
        } else {
            static const std::vector<std::string> kUiKeys = {
                "format", "group", "notes", "placement", "widget"
            };
            if (!checkAllowedKeys(uij, raw.file, ui_ptr, kUiKeys)) {
                ok = false;
            }
            if (uij.contains("format")) {
                if (!uij["format"].is_string()) {
                    addError("V-STRUCT-2", raw.file, ui_ptr + "/format",
                             "expected string for 'ui.format', got " + jsonTypeName(uij["format"]));
                    ok = false;
                } else {
                    out_def.ui.format = uij["format"].get<std::string>();
                }
            }
            if (uij.contains("group")) {
                if (!uij["group"].is_string()) {
                    addError("V-STRUCT-2", raw.file, ui_ptr + "/group",
                             "expected string for 'ui.group', got " + jsonTypeName(uij["group"]));
                    ok = false;
                } else {
                    out_def.ui.group = uij["group"].get<std::string>();
                }
            }
            if (uij.contains("placement")) {
                if (!uij["placement"].is_string()) {
                    addError("V-STRUCT-2", raw.file, ui_ptr + "/placement",
                             "expected string for 'ui.placement', got " + jsonTypeName(uij["placement"]));
                    ok = false;
                } else {
                    std::string pl = uij["placement"].get<std::string>();
                    if (pl == "body") {
                        out_def.ui.placement = UiPlacement::Body;
                    } else if (pl == "panel") {
                        out_def.ui.placement = UiPlacement::Panel;
                    } else {
                        addError("V-STRUCT-2", raw.file, ui_ptr + "/placement",
                                 "ui.placement must be 'body' or 'panel', got '" + pl + "'");
                        ok = false;
                    }
                }
            }
            if (uij.contains("widget")) {
                if (!uij["widget"].is_string()) {
                    addError("V-STRUCT-2", raw.file, ui_ptr + "/widget",
                             "expected string for 'ui.widget', got " + jsonTypeName(uij["widget"]));
                    ok = false;
                } else {
                    std::string w_str = uij["widget"].get<std::string>();
                    auto w_opt = parseUiWidget(w_str);
                    UiWidget fallback_w = defaultWidgetForParameterType(out_def.type);
                    if (!w_opt.has_value() || !isSuitableWidgetForType(out_def.type, *w_opt)) {
                        addWarning("V-PAR-5", raw.file, ui_ptr + "/widget",
                                   "'" + w_str + "' unsuitable for " +
                                       parameterTypeToString(out_def.type) + ", using '" +
                                       uiWidgetToString(fallback_w) + "'",
                                   out_def.id,
                                   std::string(drop_kind) + "/" + out_def.id);
                        out_def.ui.widget = fallback_w;
                    } else {
                        out_def.ui.widget = *w_opt;
                    }
                }
            }
        }
    }

    return ok;
}

expr::ParamCompileInfo PackageLoader::makeParamCompileInfo(const ParameterDef& def) {
    switch (def.type) {
        case ParameterType::Number:
        case ParameterType::Int:
            return {expr::ExprType::number(), false};
        case ParameterType::Bool:
            return {expr::ExprType::boolean(), false};
        case ParameterType::Enum:
            return {expr::ExprType::option(def.option_set), def.allow_none};
        case ParameterType::ResourceChoice:
            return {expr::ExprType::resource(), def.allow_none};
        case ParameterType::Slots:
            return {expr::ExprType::slots(def.option_set), false};
    }
    return {expr::ExprType::number(), false};
}

expr::CompileEnv PackageLoader::buildBaseCompileEnv() {
    expr::CompileEnv env;
    env.suggestion_budget = &m_suggestionBudget;
    env.game_attrs = m_pkg.game.attr_types;
    for (const auto& [k, decl] : m_pkg.attributes["machine"]) {
        env.machine_attrs[k] = decl.type;
    }
    for (const auto& [k, decl] : m_pkg.attributes["recipe"]) {
        env.recipe_attrs[k] = decl.type;
    }
    for (const auto& [k, decl] : m_pkg.attributes["port"]) {
        env.port_attrs[k] = decl.type;
    }
    for (const auto& [k, decl] : m_pkg.attributes["resource"]) {
        env.resource_attrs[k] = decl.type;
    }
    for (const auto& oset : m_pkg.option_sets) {
        expr::OptionSetCompileInfo info;
        for (const auto& opt : oset.options) {
            info.option_keys.push_back(opt.key);
        }
        for (const auto& [ak, adecl] : oset.attrs) {
            info.attrs[ak] = adecl.type;
        }
        env.option_sets[oset.id] = std::move(info);
    }
    for (const auto& tbl : m_pkg.tables) {
        env.tables[tbl.id] = tbl.kind;
    }
    for (const auto& res : m_pkg.resources) {
        env.resources.insert(res.id);
    }
    for (const auto& g : m_pkg.globals) {
        env.globals[g.id] = makeParamCompileInfo(g);
    }
    for (const auto& p : m_pkg.parameters) {
        env.parameters[p.id] = makeParamCompileInfo(p);
    }
    return env;
}

bool PackageLoader::compileParamStaticExprs(
    ParameterDef& def,
    const RawEntry& raw,
    bool is_global,
    const expr::CompileEnv& base_env,
    std::vector<std::string>& out_referenced_globals,
    std::vector<std::string>& out_referenced_params,
    std::string& out_cascade_root) {
    EntityScope entity_scope(m_currentEntity, std::string(is_global ? "global:" : "parameter:") + def.id);
    bool ok = true;

    auto compileField = [&](const char* field,
                            std::string_view expr_src,
                            expr::ExpectedType expected_t,
                            bool allow_opt,
                            bool allow_port,
                            expr::CompiledExpr& out_compiled) {
        expr::CompileEnv env = base_env;
        env.context = is_global ? expr::ExprContext::GlobalStatic : expr::ExprContext::ParamStatic;
        env.check_profile_params = false;
        if (is_global) {
            env.current_global_id = def.id;
        } else {
            env.current_param_id = def.id;
        }
        env.allow_option = allow_opt;
        if (allow_opt) {
            if (def.type == ParameterType::ResourceChoice) {
                env.option_type = expr::ExprType::resource();
            } else {
                env.option_type = expr::ExprType::option(def.option_set);
            }
        }
        env.allow_port_in_static = allow_port;
        env.port_has_base_resource = allow_port;

        expr::CompileResult res = expr::compile(expr_src, env, expected_t);
        if (!res.ok) {
            if (auto cause = findSecondaryCompileCause(res.error)) {
                setCause(out_cascade_root, *cause);
                ok = false;
                return;
            }
            addCompileError(res.error, raw.file, raw.json_pointer + "/" + field);
            ok = false;
            return;
        }
        if (auto cause = findFailedEntityCause(res.expr)) {
            setCause(out_cascade_root, *cause);
            ok = false;
            return;
        }
        recordExprUsage(res.expr);
        for (const auto& rg : res.expr.referenced_globals) {
            addUnique(out_referenced_globals, rg);
        }
        for (const auto& rp : res.expr.referenced_params) {
            addUnique(out_referenced_params, rp);
        }
        if (res.expr.references_port) {
            def.uses_port_in_static = true;
            def.is_port_bound = true;
        }
        out_compiled = std::move(res.expr);
    };

    const bool allow_port = (!is_global && def.type == ParameterType::ResourceChoice);

    if (def.min.is_present) {
        compileField("min", def.min.is_literal ? formatDoubleLiteral(def.min.literal_value) : def.min.expr_src,
                     expr::ExpectedType::Number, false, false, def.min.compiled_expr);
    }
    if (def.max.is_present) {
        compileField("max", def.max.is_literal ? formatDoubleLiteral(def.max.literal_value) : def.max.expr_src,
                     expr::ExpectedType::Number, false, false, def.max.compiled_expr);
    }
    if (def.count.is_present) {
        compileField("count", def.count.is_literal ? formatDoubleLiteral(def.count.literal_value) : def.count.expr_src,
                     expr::ExpectedType::Number, false, false, def.count.compiled_expr);
    }
    if (def.visible_if.is_present && !def.visible_if.is_literal) {
        compileField("visible_if", def.visible_if.expr_src,
                     expr::ExpectedType::Bool, false, allow_port, def.visible_if.compiled_expr);
    }
    if (def.allowed_if.is_present && !def.allowed_if.is_literal) {
        compileField("allowed_if", def.allowed_if.expr_src,
                     expr::ExpectedType::Bool, true, allow_port, def.allowed_if.compiled_expr);
    }

    return ok && out_cascade_root.empty();
}

void PackageLoader::runStage4() {
    // 1. Validate global structures first
    std::vector<PendingParam> pending_globals;
    for (const std::string& gid : m_globalOrder) {
        const RawEntry& raw = m_rawGlobals.at(gid);
        ParameterDef def;
        std::string cascade_root;
        const size_t errors_before = m_report.errors.size();
        if (validateParamStructure(gid, raw, true, def, cascade_root) && cascade_root.empty()) {
            pending_globals.push_back(PendingParam{gid, raw, std::move(def)});
        } else {
            if (!cascade_root.empty() && m_report.errors.size() == errors_before) {
                recordCascadeDrop("global", gid, cascade_root);
            }
            m_failedGlobals.insert(gid);
            markDropped("globals", gid);
        }
    }

    // 2. Validate parameter structures
    std::vector<PendingParam> pending_params;
    for (const std::string& pid : m_parameterOrder) {
        const RawEntry& raw = m_rawParameters.at(pid);
        ParameterDef def;
        std::string cascade_root;
        const size_t errors_before = m_report.errors.size();
        if (validateParamStructure(pid, raw, false, def, cascade_root) && cascade_root.empty()) {
            pending_params.push_back(PendingParam{pid, raw, std::move(def)});
        } else {
            if (!cascade_root.empty() && m_report.errors.size() == errors_before) {
                recordCascadeDrop("parameter", pid, cascade_root);
            }
            m_failedParameters.insert(pid);
            markDropped("parameters", pid);
        }
    }

    // Build tentative CompileEnv containing all structurally valid globals & parameters
    expr::CompileEnv base_env = buildBaseCompileEnv();
    for (const auto& pg : pending_globals) {
        base_env.globals[pg.id] = makeParamCompileInfo(pg.def);
    }
    for (const auto& pp : pending_params) {
        base_env.parameters[pp.id] = makeParamCompileInfo(pp.def);
    }

    // 3. Compile globals static expressions + cycle & transitive closure check
    std::unordered_map<std::string, std::vector<std::string>> global_deps;
    std::unordered_map<std::string, PendingParam> compiled_globals_map;

    for (auto& pg : pending_globals) {
        std::vector<std::string> ref_globals;
        std::vector<std::string> ref_params;
        std::string cascade_root;
        const size_t errors_before = m_report.errors.size();
        if (compileParamStaticExprs(pg.def, pg.raw, true, base_env, ref_globals, ref_params, cascade_root)) {
            global_deps[pg.id] = std::move(ref_globals);
            compiled_globals_map.emplace(pg.id, std::move(pg));
        } else {
            if (!cascade_root.empty() && m_report.errors.size() == errors_before) {
                recordCascadeDrop("global", pg.id, cascade_root);
            }
            m_failedGlobals.insert(pg.id);
            markDropped("globals", pg.id);
        }
    }

    // Transitive closure of globals referencing failed globals
    bool changed = true;
    while (changed) {
        changed = false;
        for (auto it = compiled_globals_map.begin(); it != compiled_globals_map.end();) {
            const std::string& gid = it->first;
            std::string failed_dep;
            for (const std::string& dep : global_deps[gid]) {
                if (m_failedGlobals.count(dep)) {
                    failed_dep = dep;
                    break;
                }
            }
            if (!failed_dep.empty()) {
                recordCascadeDrop("global", gid, "global:" + failed_dep);
                m_failedGlobals.insert(gid);
                markDropped("globals", gid);
                global_deps.erase(gid);
                it = compiled_globals_map.erase(it);
                changed = true;
            } else {
                ++it;
            }
        }
    }

    // Check global cycles (V-EXPR-6)
    expr::DependencyOrderResult g_order = expr::resolveDependencyOrder(global_deps);
    if (!g_order.ok) {
        std::string cycle_root;
        if (!g_order.cycled_nodes.empty()) {
            const std::string& first_cycled = g_order.cycled_nodes.front();
            cycle_root = "global:" + first_cycled;
            EntityScope entity_scope(m_currentEntity, cycle_root);
            const auto& raw = compiled_globals_map.at(first_cycled).raw;
            addError("V-EXPR-6", raw.file, raw.json_pointer, g_order.cycle_message, 0, 0, first_cycled);
        }
        for (const std::string& cg : g_order.cycled_nodes) {
            if (!cycle_root.empty() && ("global:" + cg) != cycle_root) {
                recordCascadeDrop("global", cg, cycle_root);
            }
            m_failedGlobals.insert(cg);
            markDropped("globals", cg);
            compiled_globals_map.erase(cg);
        }
        for (const std::string& dg : g_order.downstream_of_cycle) {
            if (!cycle_root.empty()) {
                recordCascadeDrop("global", dg, cycle_root);
            }
            m_failedGlobals.insert(dg);
            markDropped("globals", dg);
            compiled_globals_map.erase(dg);
        }
    }
    m_pkg.global_eval_order = std::move(g_order.order);

    for (const std::string& gid : m_globalOrder) {
        auto it = compiled_globals_map.find(gid);
        if (it != compiled_globals_map.end()) {
            m_pkg.global_index[gid] = m_pkg.globals.size();
            m_pkg.globals.push_back(std::move(it->second.def));
        }
    }

    // Update base_env.globals to only surviving globals
    base_env.globals.clear();
    for (const auto& g : m_pkg.globals) {
        base_env.globals[g.id] = makeParamCompileInfo(g);
    }

    // 4. Compile parameters static expressions + transitive closure check (§9.1)
    std::unordered_map<std::string, std::vector<std::string>> param_deps;
    std::unordered_map<std::string, PendingParam> compiled_params_map;

    for (auto& pp : pending_params) {
        std::vector<std::string> ref_globals;
        std::vector<std::string> ref_params;
        std::string cascade_root;
        const size_t errors_before = m_report.errors.size();
        if (compileParamStaticExprs(pp.def, pp.raw, false, base_env, ref_globals, ref_params, cascade_root)) {
            param_deps[pp.id] = std::move(ref_params);
            compiled_params_map.emplace(pp.id, std::move(pp));
        } else {
            if (!cascade_root.empty() && m_report.errors.size() == errors_before) {
                recordCascadeDrop("parameter", pp.id, cascade_root);
            }
            m_failedParameters.insert(pp.id);
            markDropped("parameters", pp.id);
        }
    }

    // Transitive closure of parameters referencing failed parameters (§9.1)
    changed = true;
    while (changed) {
        changed = false;
        for (auto it = compiled_params_map.begin(); it != compiled_params_map.end();) {
            const std::string& pid = it->first;
            std::string failed_dep;
            for (const std::string& dep : param_deps[pid]) {
                if (m_failedParameters.count(dep)) {
                    failed_dep = dep;
                    break;
                }
            }
            if (!failed_dep.empty()) {
                recordCascadeDrop("parameter", pid, "parameter:" + failed_dep);
                m_failedParameters.insert(pid);
                markDropped("parameters", pid);
                param_deps.erase(pid);
                it = compiled_params_map.erase(it);
                changed = true;
            } else {
                ++it;
            }
        }
    }

    for (const std::string& pid : m_parameterOrder) {
        auto it = compiled_params_map.find(pid);
        if (it != compiled_params_map.end()) {
            m_pkg.parameter_index[pid] = m_pkg.parameters.size();
            m_pkg.parameters.push_back(std::move(it->second.def));
        }
    }
}

// ========================================================================
// Stage 5: Metrics (§6.1, V-MET-1)
// ========================================================================

void PackageLoader::runStage5() {
    static const std::vector<std::string> kMetricKeys = {
        "aggregate", "display", "format", "is_rate", "label",
        "negative_label", "notes", "positive_label", "split_sign", "unit"
    };

    for (const std::string& mid : m_metricOrder) {
        EntityScope entity_scope(m_currentEntity, "metric:" + mid);
        const RawEntry& raw = m_rawMetrics.at(mid);
        bool ok = true;
        if (!expr::isValidSlugId(mid)) {
            addError("V-ID-1", raw.file, raw.json_pointer,
                     "invalid metric id '" + mid + "' (must match [a-z0-9_-]+)", 0, 0, mid);
            ok = false;
        }
        if (!raw.value.is_object()) {
            addError("V-STRUCT-2", raw.file, raw.json_pointer,
                     "expected object for metric, got " + jsonTypeName(raw.value));
            m_failedMetrics.insert(mid);
            markDropped("metrics", mid);
            continue;
        }

        const json& mj = raw.value;
        if (!checkAllowedKeys(mj, raw.file, raw.json_pointer, kMetricKeys)) {
            ok = false;
        }

        MetricDef mdef;
        mdef.id = mid;
        mdef.label = mid;
        if (mj.contains("label")) {
            if (!mj["label"].is_string()) {
                addError("V-STRUCT-2", raw.file, raw.json_pointer + "/label",
                         "expected string for 'label', got " + jsonTypeName(mj["label"]));
                ok = false;
            } else {
                mdef.label = mj["label"].get<std::string>();
            }
        }
        if (mj.contains("unit")) {
            if (!mj["unit"].is_string()) {
                addError("V-STRUCT-2", raw.file, raw.json_pointer + "/unit",
                         "expected string for 'unit', got " + jsonTypeName(mj["unit"]));
                ok = false;
            } else {
                mdef.unit = mj["unit"].get<std::string>();
            }
        }
        if (mj.contains("format")) {
            if (!mj["format"].is_string()) {
                addError("V-STRUCT-2", raw.file, raw.json_pointer + "/format",
                         "expected string for 'format', got " + jsonTypeName(mj["format"]));
                ok = false;
            } else {
                mdef.format = mj["format"].get<std::string>();
            }
        }
        if (mj.contains("is_rate")) {
            if (!mj["is_rate"].is_boolean()) {
                addError("V-STRUCT-2", raw.file, raw.json_pointer + "/is_rate",
                         "expected bool for 'is_rate', got " + jsonTypeName(mj["is_rate"]));
                ok = false;
            } else {
                mdef.is_rate = mj["is_rate"].get<bool>();
            }
        }

        if (mj.contains("display")) {
            if (!mj["display"].is_array()) {
                addError("V-STRUCT-2", raw.file, raw.json_pointer + "/display",
                         "expected array for 'display', got " + jsonTypeName(mj["display"]));
                ok = false;
            } else {
                mdef.display.clear();
                for (size_t di = 0; di < mj["display"].size(); ++di) {
                    const json& de = mj["display"][di];
                    std::string dptr = raw.json_pointer + "/display/" + std::to_string(di);
                    if (!de.is_string()) {
                        addError("V-STRUCT-2", raw.file, dptr,
                                 "expected string in 'display', got " + jsonTypeName(de));
                        ok = false;
                    } else {
                        std::string dstr = de.get<std::string>();
                        if (dstr == "body") {
                            mdef.display.push_back(MetricDisplayLocation::Body);
                        } else if (dstr == "tooltip") {
                            mdef.display.push_back(MetricDisplayLocation::Tooltip);
                        } else if (dstr == "totals") {
                            mdef.display.push_back(MetricDisplayLocation::Totals);
                        } else {
                            addError("V-MET-1", raw.file, dptr,
                                     "invalid metric display location '" + dstr +
                                         "' (expected 'body', 'tooltip', or 'totals')");
                            ok = false;
                        }
                    }
                }
            }
        }

        if (mj.contains("aggregate")) {
            if (!mj["aggregate"].is_string()) {
                addError("V-STRUCT-2", raw.file, raw.json_pointer + "/aggregate",
                         "expected string for 'aggregate', got " + jsonTypeName(mj["aggregate"]));
                ok = false;
            } else {
                std::string astr = mj["aggregate"].get<std::string>();
                if (astr == "sum") {
                    mdef.aggregate = MetricAggregate::Sum;
                } else if (astr == "max") {
                    mdef.aggregate = MetricAggregate::Max;
                } else if (astr == "min") {
                    mdef.aggregate = MetricAggregate::Min;
                } else if (astr == "none") {
                    mdef.aggregate = MetricAggregate::None;
                } else {
                    addError("V-MET-1", raw.file, raw.json_pointer + "/aggregate",
                             "invalid metric aggregate '" + astr +
                                 "' (expected 'sum', 'max', 'min', or 'none')");
                    ok = false;
                }
            }
        }

        bool splitSignValid = true;
        if (mj.contains("split_sign")) {
            if (!mj["split_sign"].is_boolean()) {
                addError("V-STRUCT-2", raw.file, raw.json_pointer + "/split_sign",
                         "expected bool for 'split_sign', got " + jsonTypeName(mj["split_sign"]));
                splitSignValid = false;
                ok = false;
            } else {
                mdef.split_sign = mj["split_sign"].get<bool>();
                if (mdef.split_sign && mdef.aggregate != MetricAggregate::Sum) {
                    addError("V-MET-1", raw.file, raw.json_pointer + "/split_sign",
                             "requires aggregate 'sum'");
                    ok = false;
                }
            }
        }
        if (mj.contains("positive_label")) {
            if (!mj["positive_label"].is_string()) {
                addError("V-STRUCT-2", raw.file, raw.json_pointer + "/positive_label",
                         "expected string for 'positive_label', got " + jsonTypeName(mj["positive_label"]));
                ok = false;
            } else {
                mdef.positive_label = mj["positive_label"].get<std::string>();
                if (splitSignValid && !mdef.split_sign) {
                    addError("V-MET-1", raw.file, raw.json_pointer + "/positive_label",
                             "requires 'split_sign' to be true");
                    ok = false;
                }
            }
        }
        if (mj.contains("negative_label")) {
            if (!mj["negative_label"].is_string()) {
                addError("V-STRUCT-2", raw.file, raw.json_pointer + "/negative_label",
                         "expected string for 'negative_label', got " + jsonTypeName(mj["negative_label"]));
                ok = false;
            } else {
                mdef.negative_label = mj["negative_label"].get<std::string>();
                if (splitSignValid && !mdef.split_sign) {
                    addError("V-MET-1", raw.file, raw.json_pointer + "/negative_label",
                             "requires 'split_sign' to be true");
                    ok = false;
                }
            }
        }

        if (ok) {
            m_pkg.metric_index[mid] = m_pkg.metrics.size();
            m_pkg.metrics.push_back(std::move(mdef));
        } else {
            m_failedMetrics.insert(mid);
            markDropped("metrics", mid);
        }
    }
}


} // namespace gamedata::loader_detail
