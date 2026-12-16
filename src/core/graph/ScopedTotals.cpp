#include "core/graph/ScopedTotals.h"

#include "common/NumberFormat.h"
#include "core/data/NodeEvaluator.h"
#include "core/graph/FactoryGraph.h"
#include "core/graph/FactorySolver.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <unordered_map>
#include <unordered_set>

namespace {

constexpr double kFlowEpsilon = 1e-9;
constexpr double kCountRoundingEpsilon = 1e-6;

struct ResolvedSelectorValue {
    std::string raw_key;
    std::string display_text;
    std::string badge_text;
    std::string badge_color;
    std::string option_set;
    std::string option_key;
    std::string resource_key;
};

std::string formatAttrValue(const expr::EvalValue& v) {
    if (v.isString()) {
        return v.asString();
    }
    if (v.isBool()) {
        return v.asBool() ? "Yes" : "No";
    }
    if (v.isNumber()) {
        return numfmt::formatNumber(v.asNumber(), numfmt::DisplayPrecision::Auto);
    }
    return {};
}

std::string formatAttrRawKey(const expr::EvalValue& v) {
    if (v.isString()) {
        return v.asString();
    }
    if (v.isBool()) {
        return v.asBool() ? "true" : "false";
    }
    if (v.isNumber()) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "%.12g", expr::normalizeZero(v.asNumber()));
        return buf;
    }
    return {};
}

std::string formatParamDisplayValue(
    const gamedata::GamePackage& pkg,
    const gamedata::ParameterDef& pdef,
    const gamedata::ParamValue& val) {
    if (val.isNull()) {
        return {};
    }
    if (pdef.type == gamedata::ParameterType::Enum && val.isString()) {
        const gamedata::OptionSet* oset = pkg.findOptionSet(pdef.option_set);
        if (const gamedata::OptionDef* opt = (oset != nullptr) ? oset->findOption(val.asString()) : nullptr) {
            return opt->label.empty() ? opt->key : opt->label;
        }
        return val.asString();
    }
    if (pdef.type == gamedata::ParameterType::ResourceChoice && val.isString()) {
        if (const Resource* res = pkg.findResource(val.asString())) {
            return res->name.empty() ? res->id : res->name;
        }
        return val.asString();
    }
    if (val.isBool()) {
        return val.asBool() ? "Yes" : "No";
    }
    if (val.isNumber()) {
        std::string s = numfmt::formatNumber(val.asNumber(), numfmt::DisplayPrecision::Auto);
        if (!pdef.unit.empty()) {
            if (pdef.unit != "%") {
                s += ' ';
            }
            s += pdef.unit;
        }
        return s;
    }
    if (val.isSlots()) {
        const auto& slots = val.asSlots();
        const gamedata::OptionSet* oset = pkg.findOptionSet(pdef.option_set);
        std::unordered_map<std::string, size_t> counts;
        std::vector<std::string> order;
        for (const auto& s : slots) {
            if (!s.has_value()) continue;
            if (!counts.contains(*s)) {
                order.push_back(*s);
            }
            ++counts[*s];
        }
        if (order.empty()) {
            return "Empty";
        }
        std::string out;
        for (size_t i = 0; i < order.size(); ++i) {
            if (i > 0) out += ", ";
            const std::string& key = order[i];
            std::string lbl = key;
            if (oset != nullptr) {
                if (const gamedata::OptionDef* opt = oset->findOption(key)) {
                    lbl = opt->effectiveBadgeLabel();
                }
            }
            out += std::to_string(counts[key]) + "x " + lbl;
        }
        return out;
    }
    return {};
}

ResolvedSelectorValue evaluateSelectorOnNode(
    const gamedata::GamePackage& pkg,
    const FactoryGraph& graph,
    const Node& node,
    const gamedata::GroupKeySelector& sel) {
    ResolvedSelectorValue out;
    const Machine* mach = pkg.findMachine(node.machine_key);
    const Recipe* rec = pkg.findRecipe(node.selected_recipe_key);
    const gamedata::NodeEval* eval = graph.getNodeEval(node.id);

    switch (sel.kind) {
        case gamedata::GroupKeyKind::MachineId: {
            out.raw_key = node.machine_key;
            out.display_text = (mach != nullptr && !mach->name.empty()) ? mach->name : node.machine_key;
            out.badge_text = out.display_text;
            break;
        }
        case gamedata::GroupKeyKind::MachineName: {
            out.raw_key = (mach != nullptr && !mach->name.empty()) ? mach->name : node.machine_key;
            out.display_text = out.raw_key;
            out.badge_text = out.raw_key;
            break;
        }
        case gamedata::GroupKeyKind::MachineSpeed: {
            const double spd = (mach != nullptr) ? mach->speed : 1.0;
            out.raw_key = formatAttrRawKey(expr::EvalValue::number(spd));
            out.display_text = numfmt::formatNumber(spd, numfmt::DisplayPrecision::Auto) + "x";
            out.badge_text = out.display_text;
            break;
        }
        case gamedata::GroupKeyKind::MachineAttr: {
            expr::EvalValue v = expr::EvalValue::string("");
            bool found = false;
            if (mach != nullptr) {
                if (auto it = mach->attrs.find(sel.field); it != mach->attrs.end()) {
                    v = it->second;
                    found = true;
                }
            }
            if (!found) {
                if (auto dit = pkg.base_eval_env.machine_attr_defaults.find(sel.field);
                    dit != pkg.base_eval_env.machine_attr_defaults.end()) {
                    v = dit->second;
                    found = true;
                }
            }
            if (found) {
                out.raw_key = formatAttrRawKey(v);
                out.display_text = formatAttrValue(v);
                out.badge_text = out.display_text;
            }
            break;
        }
        case gamedata::GroupKeyKind::RecipeId: {
            out.raw_key = node.selected_recipe_key;
            out.display_text = (rec != nullptr && !rec->name.empty()) ? rec->name : node.selected_recipe_key;
            out.badge_text = out.display_text;
            break;
        }
        case gamedata::GroupKeyKind::RecipeName: {
            out.raw_key = (rec != nullptr && !rec->name.empty()) ? rec->name : node.selected_recipe_key;
            out.display_text = out.raw_key;
            out.badge_text = out.raw_key;
            break;
        }
        case gamedata::GroupKeyKind::RecipeCategory: {
            if (rec != nullptr && rec->category.has_value() && !rec->category->empty()) {
                out.raw_key = *rec->category;
                out.display_text = *rec->category;
                out.badge_text = *rec->category;
            } else {
                out.raw_key = "";
                out.display_text = "(Uncategorized)";
                out.badge_text = "";
            }
            break;
        }
        case gamedata::GroupKeyKind::RecipeAttr: {
            expr::EvalValue v = expr::EvalValue::string("");
            bool found = false;
            if (rec != nullptr) {
                if (auto it = rec->attrs.find(sel.field); it != rec->attrs.end()) {
                    v = it->second;
                    found = true;
                }
            }
            if (!found) {
                if (auto dit = pkg.base_eval_env.recipe_attr_defaults.find(sel.field);
                    dit != pkg.base_eval_env.recipe_attr_defaults.end()) {
                    v = dit->second;
                    found = true;
                }
            }
            if (found) {
                out.raw_key = formatAttrRawKey(v);
                out.display_text = formatAttrValue(v);
                out.badge_text = out.display_text;
            }
            break;
        }
        case gamedata::GroupKeyKind::Param: {
            const gamedata::ParameterDef* pdef = pkg.findParameter(sel.field);
            if (pdef == nullptr || eval == nullptr) {
                break;
            }
            if (auto visIt = eval->param_visible.find(sel.field);
                visIt != eval->param_visible.end() && !visIt->second) {
                break;
            }
            auto pit = eval->resolved_params.find(sel.field);
            if (pit == eval->resolved_params.end() || pit->second.isNull()) {
                break; // Missing on this profile or unset -> clean empty bucket key
            }
            const gamedata::ParamValue& pv = pit->second;
            if (pdef->type == gamedata::ParameterType::Enum && pv.isString()) {
                out.raw_key = pv.asString();
                out.option_set = pdef->option_set;
                out.option_key = pv.asString();
                const gamedata::OptionSet* oset = pkg.findOptionSet(pdef->option_set);
                if (const gamedata::OptionDef* opt = (oset != nullptr) ? oset->findOption(pv.asString()) : nullptr) {
                    out.display_text = opt->label.empty() ? opt->key : opt->label;
                    out.badge_text = opt->effectiveBadgeLabel();
                    out.badge_color = opt->badge_color;
                } else {
                    out.display_text = pv.asString();
                    out.badge_text = pv.asString();
                }
            } else if (pdef->type == gamedata::ParameterType::ResourceChoice && pv.isString()) {
                out.raw_key = pv.asString();
                out.resource_key = pv.asString();
                const Resource* res = pkg.findResource(pv.asString());
                out.display_text = (res != nullptr && !res->name.empty()) ? res->name : pv.asString();
                out.badge_text = out.display_text;
            } else if (pv.isBool()) {
                out.raw_key = pv.asBool() ? "true" : "false";
                out.display_text = pv.asBool() ? "Yes" : "No";
                out.badge_text = out.display_text;
            } else if (pv.isNumber()) {
                out.raw_key = formatAttrRawKey(expr::EvalValue::number(pv.asNumber()));
                out.display_text = formatParamDisplayValue(pkg, *pdef, pv);
                out.badge_text = out.display_text;
            } else if (pv.isSlots()) {
                std::string key;
                for (size_t i = 0; i < pv.asSlots().size(); ++i) {
                    if (i > 0) key.push_back(',');
                    if (pv.asSlots()[i].has_value()) {
                        key += *pv.asSlots()[i];
                    }
                }
                out.raw_key = std::move(key);
                out.display_text = formatParamDisplayValue(pkg, *pdef, pv);
                out.badge_text = out.display_text;
            }
            break;
        }
    }

    return out;
}

std::string nodeDisplayName(const gamedata::GamePackage& pkg, const Node& node) {
    if (!node.name.empty()) {
        return node.name;
    }
    if (const Recipe* rec = pkg.findRecipe(node.selected_recipe_key); rec != nullptr && !rec->name.empty()) {
        return rec->name;
    }
    if (!node.selected_recipe_key.empty()) {
        return node.selected_recipe_key;
    }
    return "Node #" + std::to_string(node.id);
}

std::vector<const Node*> collectScopedActiveNodes(
    const FactoryGraph& graph,
    TotalsScope scope,
    std::span<const uint64_t> selectedNodeIds,
    std::span<const uint64_t> subgraphNodeIds) {
    std::vector<const Node*> nodes;
    if (scope == TotalsScope::Selection) {
        std::unordered_set<uint64_t> seen;
        seen.reserve(selectedNodeIds.size());
        for (uint64_t nid : selectedNodeIds) {
            if (!seen.insert(nid).second) continue;
            const Node* n = graph.getNode(nid);
            if (n == nullptr || graph.isNodeEffectivelyMuted(n->id) || n->is_unresolved) continue;
            nodes.push_back(n);
        }
    } else if (scope == TotalsScope::Subgraph) {
        std::unordered_set<uint64_t> seen;
        seen.reserve(subgraphNodeIds.size());
        for (uint64_t nid : subgraphNodeIds) {
            if (!seen.insert(nid).second) continue;
            const Node* n = graph.getNode(nid);
            if (n == nullptr || graph.isNodeEffectivelyMuted(n->id) || n->is_unresolved) continue;
            nodes.push_back(n);
        }
    } else {
        const auto& all = graph.getNodes();
        nodes.reserve(all.size());
        for (const Node& n : all) {
            if (graph.isNodeEffectivelyMuted(n.id) || n.is_unresolved) continue;
            nodes.push_back(&n);
        }
    }

    std::sort(nodes.begin(), nodes.end(), [](const Node* a, const Node* b) {
        return a->id < b->id;
    });
    return nodes;
}

std::vector<gamedata::MetricTotal> filterMetricsForSummary(
    const gamedata::GamePackage& pkg,
    const std::vector<gamedata::MetricTotal>& aggregated,
    const gamedata::PanelSectionDef& sec) {
    std::unordered_map<std::string, const gamedata::MetricTotal*> byId;
    byId.reserve(aggregated.size());
    for (const auto& mt : aggregated) {
        byId.emplace(mt.metric_id, &mt);
    }

    std::vector<gamedata::MetricTotal> out;
    if (sec.has_explicit_metrics) {
        out.reserve(sec.metrics.size());
        for (const std::string& mid : sec.metrics) {
            if (auto it = byId.find(mid);
                it != byId.end() && it->second->has_value && it->second->contributing_nodes > 0) {
                out.push_back(*it->second);
            }
        }
        return out;
    }

    // Default: all active metrics with display containing `totals`
    for (const auto& mt : aggregated) {
        if (!mt.has_value || mt.contributing_nodes == 0) continue;
        const gamedata::MetricDef* mdef = pkg.findMetric(mt.metric_id);
        if (mdef == nullptr) continue;
        if (std::find(mdef->display.begin(), mdef->display.end(),
                      gamedata::MetricDisplayLocation::Totals) == mdef->display.end()) {
            continue;
        }
        out.push_back(mt);
    }
    return out;
}

ResourceBalanceResult computeResourceBalance(
    const FactoryGraph& graph,
    const std::vector<const Node*>& scopedNodes,
    const std::unordered_set<uint64_t>& scopedNodeIdSet,
    const gamedata::PanelSectionDef& sec) {
    ResourceBalanceResult result;
    if (scopedNodes.empty()) {
        return result;
    }

    const gamedata::GamePackage& pkg = graph.getGameData();
    const bool filterKinds = !sec.resource_kinds.empty();
    std::unordered_set<std::string> allowedKinds(sec.resource_kinds.begin(), sec.resource_kinds.end());

    auto resourceMatchesKind = [&](const std::string& resKey) -> bool {
        if (!filterKinds) return true;
        const Resource* res = pkg.findResource(resKey);
        return (res != nullptr) && allowedKinds.contains(res->kind);
    };

    // Pre-index internal OK wire flows per port within the scoped node set in O(|E|).
    std::unordered_map<uint64_t, double> internalInFlowByPort;
    std::unordered_map<uint64_t, double> internalOutFlowByPort;
    for (const Connection& c : graph.getConnections()) {
        if (c.state != WireState::OK || c.rate <= kFlowEpsilon) {
            continue;
        }
        const Port* fromP = graph.getPort(c.from_port);
        const Port* toP = graph.getPort(c.to_port);
        if (fromP == nullptr || toP == nullptr) {
            continue;
        }
        const bool fromInScope = scopedNodeIdSet.contains(fromP->node_id);
        const bool toInScope = scopedNodeIdSet.contains(toP->node_id);
        if (fromInScope && toInScope) {
            internalOutFlowByPort[fromP->id] += c.rate;
            internalInFlowByPort[toP->id] += c.rate;
        }
    }

    struct Bucket {
        double rate = 0.0;
        std::unordered_set<uint64_t> nodes;
    };
    std::unordered_map<std::string, Bucket> inputBuckets;
    std::unordered_map<std::string, Bucket> outputBuckets;
    std::unordered_map<std::string, Bucket> excessBuckets;

    for (const Node* node : scopedNodes) {
        // Virtual ResourceSource (Import) contributes its active output flow directly to Net Inputs (Imports)
        // and never to Net Outputs (Exports), per ADD-10.
        if (node->kind == NodeKind::ResourceSource) {
            for (uint64_t pid : node->output_ports) {
                const Port* p = graph.getPort(pid);
                if (p == nullptr || !p->active || p->resource_key.empty()) {
                    continue;
                }
                if (!resourceMatchesKind(p->resource_key)) {
                    continue;
                }
                const double excess = (p->excess_rate > kFlowEpsilon) ? p->excess_rate : 0.0;
                if (sec.show_excess && excess > kFlowEpsilon) {
                    auto& eb = excessBuckets[p->resource_key];
                    eb.rate += excess;
                    eb.nodes.insert(node->id);
                }
                if (sec.show_inputs && p->rate > kFlowEpsilon) {
                    const double netImport = std::max(0.0, p->rate - excess);
                    if (netImport > kFlowEpsilon) {
                        auto& ib = inputBuckets[p->resource_key];
                        ib.rate += netImport;
                        ib.nodes.insert(node->id);
                    }
                }
            }
            continue;
        }

        // Virtual ResourceSink (Export) contributes its active input flow directly to Net Outputs (Exports)
        // and never to Net Inputs (Imports), per ADD-10.
        if (node->kind == NodeKind::ResourceSink) {
            if (sec.show_outputs) {
                for (uint64_t pid : node->input_ports) {
                    const Port* p = graph.getPort(pid);
                    if (p == nullptr || !p->active || p->resource_key.empty() || p->rate <= kFlowEpsilon) {
                        continue;
                    }
                    if (!resourceMatchesKind(p->resource_key)) {
                        continue;
                    }
                    auto& ob = outputBuckets[p->resource_key];
                    ob.rate += p->rate;
                    ob.nodes.insert(node->id);
                }
            }
            continue;
        }

        if (sec.show_inputs) {
            for (uint64_t pid : node->input_ports) {
                const Port* p = graph.getPort(pid);
                if (p == nullptr || !p->active || p->resource_key.empty() || p->rate <= kFlowEpsilon) {
                    continue;
                }
                if (!resourceMatchesKind(p->resource_key)) {
                    continue;
                }
                double internalIn = 0.0;
                if (auto it = internalInFlowByPort.find(pid); it != internalInFlowByPort.end()) {
                    internalIn = it->second;
                }
                const double extIn = p->rate - internalIn;
                if (extIn > kFlowEpsilon) {
                    auto& b = inputBuckets[p->resource_key];
                    b.rate += extIn;
                    b.nodes.insert(node->id);
                }
            }
        }

        if (sec.show_outputs || sec.show_excess) {
            for (uint64_t pid : node->output_ports) {
                const Port* p = graph.getPort(pid);
                if (p == nullptr || !p->active || p->resource_key.empty()) {
                    continue;
                }
                if (!resourceMatchesKind(p->resource_key)) {
                    continue;
                }
                const double excess = (p->excess_rate > kFlowEpsilon) ? p->excess_rate : 0.0;
                if (sec.show_excess && excess > kFlowEpsilon) {
                    auto& b = excessBuckets[p->resource_key];
                    b.rate += excess;
                    b.nodes.insert(node->id);
                }
                if (sec.show_outputs && p->rate > kFlowEpsilon) {
                    double internalOut = 0.0;
                    if (auto it = internalOutFlowByPort.find(pid); it != internalOutFlowByPort.end()) {
                        internalOut = it->second;
                    }
                    const double extOut = p->rate - internalOut - excess;
                    if (extOut > kFlowEpsilon) {
                        auto& b = outputBuckets[p->resource_key];
                        b.rate += extOut;
                        b.nodes.insert(node->id);
                    }
                }
            }
        }
    }

    auto finalizeBuckets = [&](const std::unordered_map<std::string, Bucket>& src) {
        std::vector<ResourceBalanceRow> rows;
        rows.reserve(src.size());
        for (const auto& [resKey, b] : src) {
            if (b.rate <= kFlowEpsilon) continue;
            ResourceBalanceRow row;
            row.resource_key = resKey;
            if (const Resource* res = pkg.findResource(resKey)) {
                row.display_name = res->name.empty() ? res->id : res->name;
                row.resource_kind = res->kind;
            } else {
                row.display_name = resKey;
            }
            row.rate_per_s = b.rate;
            row.contributing_node_ids.assign(b.nodes.begin(), b.nodes.end());
            std::sort(row.contributing_node_ids.begin(), row.contributing_node_ids.end());
            rows.push_back(std::move(row));
        }
        std::sort(rows.begin(), rows.end(), [](const ResourceBalanceRow& a, const ResourceBalanceRow& b) {
            if (std::abs(a.rate_per_s - b.rate_per_s) > kFlowEpsilon) {
                return a.rate_per_s > b.rate_per_s;
            }
            if (a.display_name != b.display_name) {
                return a.display_name < b.display_name;
            }
            return a.resource_key < b.resource_key;
        });
        return rows;
    };

    if (sec.show_inputs) result.inputs = finalizeBuckets(inputBuckets);
    if (sec.show_outputs) result.outputs = finalizeBuckets(outputBuckets);
    if (sec.show_excess) result.excess = finalizeBuckets(excessBuckets);
    return result;
}

double metricSortScalar(const gamedata::MetricTotal& mt) {
    return mt.split_sign ? mt.net_sum : mt.value;
}

std::vector<GroupBreakdownRow> computeGroupBreakdown(
    const FactoryGraph& graph,
    const FactorySolver& solver,
    const std::vector<const Node*>& scopedNodes,
    const gamedata::PanelSectionDef& sec) {
    std::vector<GroupBreakdownRow> rows;
    if (scopedNodes.empty()) {
        return rows;
    }

    const gamedata::GamePackage& pkg = graph.getGameData();
    const gamedata::ResolvedGlobals& globals = graph.getResolvedGlobals();

    const std::vector<gamedata::GroupKeySelector>& groupKeys = sec.group_by;
    const gamedata::GroupKeySelector defaultMachineKey{gamedata::GroupKeyKind::MachineId, {}, "machine.id"};

    struct Accum {
        GroupBreakdownRow row;
        double sum_ceil_accum = 0.0;
        std::vector<gamedata::NodeMetricsResult> group_metrics;
    };
    std::unordered_map<std::string, size_t> bucketIndex;
    std::vector<Accum> buckets;

    const bool needInlineMetric = sec.row.inline_metric.has_value() && !sec.row.inline_metric->empty();

    for (const Node* node : scopedNodes) {
        if (node->isVirtualTerminal()) {
            continue;
        }
        const gamedata::NodeEval* eval = graph.getNodeEval(node->id);
        if (!gamedata::evaluatePanelNodeFilter(
                pkg, sec.filter, node->machine_key, node->selected_recipe_key,
                eval, node->machine_count, node->crafts, globals)) {
            continue;
        }

        // Build multi-key bucket identifier
        std::string bucketKey;
        std::vector<ResolvedSelectorValue> keyVals;
        if (groupKeys.empty()) {
            keyVals.push_back(evaluateSelectorOnNode(pkg, graph, *node, defaultMachineKey));
            bucketKey = keyVals.back().raw_key;
        } else {
            keyVals.reserve(groupKeys.size());
            for (size_t ki = 0; ki < groupKeys.size(); ++ki) {
                if (ki > 0) bucketKey.push_back('\0');
                ResolvedSelectorValue kv = evaluateSelectorOnNode(pkg, graph, *node, groupKeys[ki]);
                bucketKey += kv.raw_key;
                keyVals.push_back(std::move(kv));
            }
        }

        auto [it, inserted] = bucketIndex.emplace(bucketKey, buckets.size());
        if (inserted) {
            Accum acc;
            acc.row.bucket_key = bucketKey;
            acc.row.icon_mode = sec.row.icon_mode;
            acc.row.machine_key = node->machine_key;

            // Icon resolution on representative node
            if (sec.row.icon_mode == gamedata::GroupRowIconMode::NodeIcon) {
                if (eval != nullptr) {
                    const gamedata::ResolvedNodeIcon rni = gamedata::resolveNodeIcon(
    pkg, node->machine_key, *eval, node->selected_recipe_key, &globals);
                    if (!rni.fallback_icon_id.empty()) {
                        acc.row.variant_icon_id = rni.icon_id;
                    }
                }
            } else if (sec.row.icon_mode == gamedata::GroupRowIconMode::Param && !sec.row.icon_param_id.empty()) {
                gamedata::GroupKeySelector iconSel{gamedata::GroupKeyKind::Param, sec.row.icon_param_id, "param." + sec.row.icon_param_id};
                ResolvedSelectorValue iv = evaluateSelectorOnNode(pkg, graph, *node, iconSel);
                acc.row.icon_option_set = iv.option_set;
                acc.row.icon_option_key = iv.option_key;
                acc.row.icon_resource_key = iv.resource_key;
            }

            // Label resolution
            if (sec.row.label.has_value()) {
                ResolvedSelectorValue lv = evaluateSelectorOnNode(pkg, graph, *node, *sec.row.label);
                acc.row.label = !lv.display_text.empty() ? lv.display_text : "(None)";
            } else if (!keyVals.empty()) {
                acc.row.label = !keyVals[0].display_text.empty() ? keyVals[0].display_text : "(None)";
            } else {
                acc.row.label = node->machine_key;
            }

            // Badge resolution (explicit or auto-inferred from secondary group_by keys)
            if (sec.row.badge.has_value()) {
                ResolvedSelectorValue bv = evaluateSelectorOnNode(pkg, graph, *node, *sec.row.badge);
                acc.row.badge_text = !bv.badge_text.empty() ? bv.badge_text : bv.display_text;
                acc.row.badge_color = bv.badge_color;
                acc.row.badge_option_set = bv.option_set;
                acc.row.badge_option_key = bv.option_key;
            } else if (!sec.row.badge_explicitly_null && keyVals.size() > 1) {
                // Auto-join secondary non-empty group_by values so multi-key buckets remain visually distinct
                std::string combined;
                for (size_t ki = 1; ki < keyVals.size(); ++ki) {
                    const std::string& part = !keyVals[ki].badge_text.empty()
                        ? keyVals[ki].badge_text
                        : keyVals[ki].display_text;
                    if (part.empty()) continue;
                    if (!combined.empty()) combined += " / ";
                    combined += part;
                    if (acc.row.badge_color.empty() && !keyVals[ki].badge_color.empty()) {
                        acc.row.badge_color = keyVals[ki].badge_color;
                    }
                    if (acc.row.badge_option_key.empty() && !keyVals[ki].option_key.empty()) {
                        acc.row.badge_option_set = keyVals[ki].option_set;
                        acc.row.badge_option_key = keyVals[ki].option_key;
                    }
                }
                acc.row.badge_text = std::move(combined);
            }

            buckets.push_back(std::move(acc));
        }

        Accum& acc = buckets[it->second];
        const double mc = std::max(0.0, node->machine_count);
        acc.row.exact_machines += mc;
        acc.sum_ceil_accum += std::ceil(std::max(0.0, mc - kCountRoundingEpsilon));
        acc.row.node_ids.push_back(node->id);

        if (needInlineMetric) {
            if (const gamedata::NodeMetricsResult* nm = solver.getNodeMetrics(node->id)) {
                acc.group_metrics.push_back(*nm);
            }
        }
    }

    rows.reserve(buckets.size());
    for (Accum& acc : buckets) {
        if (sec.count_rounding == gamedata::CountRoundingMode::CeilSum) {
            acc.row.rounded_machines = std::ceil(std::max(0.0, acc.row.exact_machines - kCountRoundingEpsilon));
        } else {
            acc.row.rounded_machines = acc.sum_ceil_accum;
        }
        std::sort(acc.row.node_ids.begin(), acc.row.node_ids.end());

        if (needInlineMetric) {
            const std::string& mid = *sec.row.inline_metric;
            const auto totals = gamedata::aggregateMetricTotals(pkg, acc.group_metrics);
            for (const auto& mt : totals) {
                if (mt.metric_id == mid) {
                    acc.row.has_inline_metric = true;
                    acc.row.inline_metric = mt;
                    break;
                }
            }
            if (!acc.row.has_inline_metric) {
                if (const gamedata::MetricDef* mdef = pkg.findMetric(mid)) {
                    acc.row.has_inline_metric = true;
                    acc.row.inline_metric.metric_id = mid;
                    acc.row.inline_metric.aggregate = mdef->aggregate;
                    acc.row.inline_metric.split_sign = mdef->split_sign;
                    acc.row.inline_metric.has_value = false;
                }
            }
        }

        rows.push_back(std::move(acc.row));
    }

    std::sort(rows.begin(), rows.end(), [&](const GroupBreakdownRow& a, const GroupBreakdownRow& b) {
        auto tieBreak = [&]() {
            if (a.label != b.label) return a.label < b.label;
            if (a.badge_text != b.badge_text) return a.badge_text < b.badge_text;
            return a.bucket_key < b.bucket_key;
        };

        switch (sec.sort) {
            case gamedata::GroupBreakdownSort::RoundedDesc:
                if (std::abs(a.rounded_machines - b.rounded_machines) > kFlowEpsilon)
                    return a.rounded_machines > b.rounded_machines;
                if (std::abs(a.exact_machines - b.exact_machines) > kFlowEpsilon)
                    return a.exact_machines > b.exact_machines;
                return tieBreak();
            case gamedata::GroupBreakdownSort::RoundedAsc:
                if (std::abs(a.rounded_machines - b.rounded_machines) > kFlowEpsilon)
                    return a.rounded_machines < b.rounded_machines;
                if (std::abs(a.exact_machines - b.exact_machines) > kFlowEpsilon)
                    return a.exact_machines < b.exact_machines;
                return tieBreak();
            case gamedata::GroupBreakdownSort::ExactDesc:
                if (std::abs(a.exact_machines - b.exact_machines) > kFlowEpsilon)
                    return a.exact_machines > b.exact_machines;
                if (std::abs(a.rounded_machines - b.rounded_machines) > kFlowEpsilon)
                    return a.rounded_machines > b.rounded_machines;
                return tieBreak();
            case gamedata::GroupBreakdownSort::ExactAsc:
                if (std::abs(a.exact_machines - b.exact_machines) > kFlowEpsilon)
                    return a.exact_machines < b.exact_machines;
                if (std::abs(a.rounded_machines - b.rounded_machines) > kFlowEpsilon)
                    return a.rounded_machines < b.rounded_machines;
                return tieBreak();
            case gamedata::GroupBreakdownSort::LabelAsc:
                return tieBreak();
            case gamedata::GroupBreakdownSort::LabelDesc:
                if (a.label != b.label) return a.label > b.label;
                if (a.badge_text != b.badge_text) return a.badge_text > b.badge_text;
                return a.bucket_key > b.bucket_key;
            case gamedata::GroupBreakdownSort::MetricDesc: {
                const bool aHas = a.has_inline_metric && a.inline_metric.has_value;
                const bool bHas = b.has_inline_metric && b.inline_metric.has_value;
                if (aHas != bHas) return aHas;
                if (aHas) {
                    const double av = metricSortScalar(a.inline_metric);
                    const double bv = metricSortScalar(b.inline_metric);
                    if (std::abs(av - bv) > kFlowEpsilon) return av > bv;
                }
                if (std::abs(a.rounded_machines - b.rounded_machines) > kFlowEpsilon)
                    return a.rounded_machines > b.rounded_machines;
                return tieBreak();
            }
            case gamedata::GroupBreakdownSort::MetricAsc: {
                const bool aHas = a.has_inline_metric && a.inline_metric.has_value;
                const bool bHas = b.has_inline_metric && b.inline_metric.has_value;
                if (aHas != bHas) return aHas;
                if (aHas) {
                    const double av = metricSortScalar(a.inline_metric);
                    const double bv = metricSortScalar(b.inline_metric);
                    if (std::abs(av - bv) > kFlowEpsilon) return av < bv;
                }
                if (std::abs(a.rounded_machines - b.rounded_machines) > kFlowEpsilon)
                    return a.rounded_machines < b.rounded_machines;
                return tieBreak();
            }
        }
        return tieBreak();
    });

    return rows;
}

std::vector<NodeListRow> computeNodeList(
    const FactoryGraph& graph,
    const FactorySolver& solver,
    const std::vector<const Node*>& scopedNodes,
    const gamedata::PanelSectionDef& sec) {
    std::vector<NodeListRow> out;
    if (scopedNodes.empty()) {
        return out;
    }

    const gamedata::GamePackage& pkg = graph.getGameData();
    const gamedata::ResolvedGlobals& globals = graph.getResolvedGlobals();
    const std::vector<std::string>& cols = sec.columns;

    for (const Node* node : scopedNodes) {
        if (node->isVirtualTerminal()) {
            continue;
        }
        const gamedata::NodeEval* eval = graph.getNodeEval(node->id);
        if (!gamedata::evaluatePanelNodeFilter(
                pkg, sec.filter, node->machine_key, node->selected_recipe_key,
                eval, node->machine_count, node->crafts, globals)) {
            continue;
        }

        NodeListRow row;
        row.node_id = node->id;
        row.display_name = nodeDisplayName(pkg, *node);
        row.machine_key = node->machine_key;
        if (const Machine* mach = pkg.findMachine(node->machine_key)) {
            row.machine_name = mach->name.empty() ? mach->id : mach->name;
        }
        if (eval != nullptr) {
            const gamedata::ResolvedNodeIcon rni = gamedata::resolveNodeIcon(
    pkg, node->machine_key, *eval, node->selected_recipe_key, &globals);
            if (!rni.fallback_icon_id.empty()) {
                row.variant_icon_id = rni.icon_id;
            }
        }
        row.machine_count = node->machine_count;

        const gamedata::NodeMetricsResult* nmRes = solver.getNodeMetrics(node->id);
        row.cells.reserve(cols.size());
        for (const std::string& colId : cols) {
            NodeListMetricCell cell;
            cell.column_id = colId;
            if (colId == "machine_count") {
                cell.has_value = true;
                cell.value = node->machine_count;
            } else if (colId.rfind("param.", 0) == 0) {
                cell.is_param = true;
                const std::string pid = colId.substr(6);
                const gamedata::ParameterDef* pdef = pkg.findParameter(pid);
                if (pdef != nullptr && eval != nullptr) {
                    auto visIt = eval->param_visible.find(pid);
                    const bool paramVisible = (visIt == eval->param_visible.end() || visIt->second);
                    if (paramVisible) {
                        auto valIt = eval->resolved_params.find(pid);
                        if (valIt != eval->resolved_params.end() && !valIt->second.isNull()) {
                            cell.has_value = true;
                            if (valIt->second.isNumber()) {
                                cell.value = valIt->second.asNumber();
                            }
                            if (pdef->type == gamedata::ParameterType::Enum && valIt->second.isString()) {
                                const std::string& optKey = valIt->second.asString();
                                cell.option_set = pdef->option_set;
                                cell.option_key = optKey;
                                const gamedata::OptionSet* oset = pkg.findOptionSet(pdef->option_set);
                                if (const gamedata::OptionDef* opt =
                                        (oset != nullptr) ? oset->findOption(optKey) : nullptr) {
                                    cell.display_text = opt->effectiveBadgeLabel();
                                    cell.badge_color = opt->badge_color;
                                } else {
                                    cell.display_text = optKey;
                                }
                            } else {
                                cell.display_text = formatParamDisplayValue(pkg, *pdef, valIt->second);
                            }
                        }
                    }
                }
            } else if (nmRes != nullptr) {
                if (const gamedata::EvaluatedNodeMetric* nm = nmRes->findMetric(colId);
                    nm != nullptr && nm->enabled) {
                    if (nm->status == gamedata::EvalStatus::ERROR) {
                        cell.is_error = true;
                    } else {
                        cell.has_value = true;
                        cell.value = nm->value;
                    }
                }
            }
            row.cells.push_back(std::move(cell));
        }

        out.push_back(std::move(row));
    }

    std::sort(out.begin(), out.end(), [](const NodeListRow& a, const NodeListRow& b) {
        if (std::abs(a.machine_count - b.machine_count) > kFlowEpsilon) {
            return a.machine_count > b.machine_count;
        }
        if (a.display_name != b.display_name) {
            return a.display_name < b.display_name;
        }
        return a.node_id < b.node_id;
    });
    return out;
}

} // namespace

std::vector<gamedata::PanelSectionDef> resolveTotalsSections(const gamedata::GamePackage& pkg) {
    if (pkg.has_totals_sections) {
        return pkg.totals_sections;
    }
    return gamedata::makeDefaultTotalsSections();
}

ScopedTotalsResult computeScopedTotals(
    const FactoryGraph& graph,
    const FactorySolver& solver,
    TotalsScope scope,
    std::span<const uint64_t> selectedNodeIds,
    std::span<const gamedata::PanelSectionDef> sections,
    std::span<const uint64_t> subgraphNodeIds) {
    ScopedTotalsResult result;
    result.scope = scope;

    const gamedata::GamePackage& pkg = graph.getGameData();
    const std::vector<const Node*> scopedNodes = collectScopedActiveNodes(
        graph, scope, selectedNodeIds, subgraphNodeIds);
    result.scoped_node_count = scopedNodes.size();

    std::unordered_set<uint64_t> scopedNodeIdSet;
    scopedNodeIdSet.reserve(scopedNodes.size());
    for (const Node* n : scopedNodes) {
        scopedNodeIdSet.insert(n->id);
    }

    // Lazily aggregate scoped metrics at most once across all MetricsSummary blocks in this call.
    bool scopedMetricsComputed = false;
    std::vector<gamedata::MetricTotal> scopedAllMetrics;
    auto getScopedAllMetrics = [&]() -> const std::vector<gamedata::MetricTotal>& {
        if (!scopedMetricsComputed) {
            scopedMetricsComputed = true;
            std::vector<gamedata::NodeMetricsResult> slice;
            slice.reserve(scopedNodes.size());
            for (const Node* n : scopedNodes) {
                if (const gamedata::NodeMetricsResult* nm = solver.getNodeMetrics(n->id)) {
                    slice.push_back(*nm);
                }
            }
            scopedAllMetrics = gamedata::aggregateMetricTotals(pkg, slice);
        }
        return scopedAllMetrics;
    };

    const gamedata::ResolvedGlobals& globals = graph.getResolvedGlobals();

    result.sections.reserve(sections.size());
    for (const gamedata::PanelSectionDef& sec : sections) {
        EvaluatedPanelSection evalSec;
        evalSec.kind = sec.kind;
        evalSec.title = sec.title;
        evalSec.default_open = sec.default_open;
        evalSec.visible = gamedata::evaluatePanelVisibility(pkg, sec.visible_if, globals);

        if (evalSec.visible) {
            switch (sec.kind) {
                case gamedata::PanelBlockKind::MetricsSummary:
                    evalSec.metrics = filterMetricsForSummary(pkg, getScopedAllMetrics(), sec);
                    break;
                case gamedata::PanelBlockKind::ResourceBalance:
                    evalSec.balance = computeResourceBalance(graph, scopedNodes, scopedNodeIdSet, sec);
                    break;
                case gamedata::PanelBlockKind::GroupBreakdown:
                    evalSec.groups = computeGroupBreakdown(graph, solver, scopedNodes, sec);
                    break;
                case gamedata::PanelBlockKind::GlobalsGroup:
                    evalSec.has_explicit_globals = sec.has_explicit_globals;
                    evalSec.globals = sec.globals;
                    break;
                case gamedata::PanelBlockKind::NodeList:
                    evalSec.node_list_columns = sec.columns;
                    evalSec.nodes = computeNodeList(graph, solver, scopedNodes, sec);
                    break;
            }
        }

        result.sections.push_back(std::move(evalSec));
    }

    return result;
}

ScopedTotalsResult computeScopedTotals(
    const FactoryGraph& graph,
    const FactorySolver& solver,
    TotalsScope scope,
    std::span<const uint64_t> selectedNodeIds,
    std::span<const uint64_t> subgraphNodeIds) {
    const auto sections = resolveTotalsSections(graph.getGameData());
    return computeScopedTotals(graph, solver, scope, selectedNodeIds, sections, subgraphNodeIds);
}

GroupBreakdownTooltipData computeGroupBreakdownTooltip(
    const FactoryGraph& graph,
    const FactorySolver& solver,
    const gamedata::PanelSectionDef& sectionDef,
    const GroupBreakdownRow& row,
    size_t maxListedNodes) {
    GroupBreakdownTooltipData out;
    out.bucket_key = row.bucket_key;

    const gamedata::GamePackage& pkg = graph.getGameData();

    std::vector<const Node*> nodes;
    nodes.reserve(row.node_ids.size());
    std::vector<gamedata::NodeMetricsResult> groupMetrics;
    groupMetrics.reserve(row.node_ids.size());

    for (uint64_t nid : row.node_ids) {
        const Node* n = graph.getNode(nid);
        if (n == nullptr || graph.isNodeEffectivelyMuted(n->id) || n->is_unresolved) continue;
        nodes.push_back(n);
        if (const gamedata::NodeMetricsResult* nm = solver.getNodeMetrics(nid)) {
            groupMetrics.push_back(*nm);
        }
    }

    // 1. Aggregated metrics via aggregateMetricTotals()
    if (sectionDef.tooltip.metrics_mode != gamedata::GroupTooltipMetricsMode::None) {
        const auto allTotals = gamedata::aggregateMetricTotals(pkg, groupMetrics);
        if (sectionDef.tooltip.metrics_mode == gamedata::GroupTooltipMetricsMode::Explicit) {
            std::unordered_map<std::string, const gamedata::MetricTotal*> byId;
            for (const auto& mt : allTotals) {
                byId.emplace(mt.metric_id, &mt);
            }
            for (const std::string& mid : sectionDef.tooltip.metrics) {
                if (auto it = byId.find(mid); it != byId.end() && it->second->has_value) {
                    out.metrics.push_back(*it->second);
                }
            }
        } else {
            for (const auto& mt : allTotals) {
                if (mt.has_value) {
                    out.metrics.push_back(mt);
                }
            }
        }
    }

    // 2. Shared / key parameter summary across nodes in this bucket (in pack declaration order)
    if (!nodes.empty()) {
        for (const gamedata::ParameterDef& pdef : pkg.parameters) {
            if (pdef.uses_port_in_static) continue;
            size_t presentCount = 0;
            std::string firstValue;
            bool mixed = false;
            for (const Node* n : nodes) {
                const gamedata::NodeEval* eval = graph.getNodeEval(n->id);
                if (eval == nullptr) continue;
                auto visIt = eval->param_visible.find(pdef.id);
                if (visIt != eval->param_visible.end() && !visIt->second) {
                    continue;
                }
                auto pit = eval->resolved_params.find(pdef.id);
                if (pit == eval->resolved_params.end() || pit->second.isNull()) {
                    continue;
                }
                const std::string formatted = formatParamDisplayValue(pkg, pdef, pit->second);
                if (formatted.empty()) continue;
                if (presentCount == 0) {
                    firstValue = formatted;
                } else if (formatted != firstValue) {
                    mixed = true;
                }
                ++presentCount;
            }
            if (presentCount > 0) {
                GroupBreakdownParamSummary ps;
                ps.param_id = pdef.id;
                ps.label = pdef.label.empty() ? pdef.id : pdef.label;
                if (mixed || presentCount < nodes.size()) {
                    ps.value = mixed ? "Mixed" : (firstValue + " (partial)");
                } else {
                    ps.value = std::move(firstValue);
                }
                out.params.push_back(std::move(ps));
            }
        }
    }

    // 3. Contributing nodes list (top N by machine count desc, then display name, then ID)
    out.total_node_count = nodes.size();
    if (sectionDef.tooltip.show_nodes && !nodes.empty()) {
        std::vector<GroupBreakdownNodeEntry> entries;
        entries.reserve(nodes.size());
        for (const Node* n : nodes) {
            entries.push_back(GroupBreakdownNodeEntry{
                n->id,
                nodeDisplayName(pkg, *n),
                n->machine_count
            });
        }
        std::sort(entries.begin(), entries.end(),
                  [](const GroupBreakdownNodeEntry& a, const GroupBreakdownNodeEntry& b) {
                      if (std::abs(a.machine_count - b.machine_count) > kFlowEpsilon) {
                          return a.machine_count > b.machine_count;
                      }
                      if (a.display_name != b.display_name) {
                          return a.display_name < b.display_name;
                      }
                      return a.node_id < b.node_id;
                  });
        if (entries.size() > maxListedNodes) {
            out.overflow_node_count = entries.size() - maxListedNodes;
            entries.resize(maxListedNodes);
        }
        out.top_nodes = std::move(entries);
    }

    return out;
}

std::string formatPackPanelKey(std::string_view gameId, std::string_view panelId) {
    std::string out;
    out.reserve(gameId.size() + 1 + panelId.size());
    out.append(gameId);
    out.push_back(':');
    out.append(panelId);
    return out;
}

std::string formatPackPanelWindowName(
    std::string_view gameId,
    const gamedata::CustomPanelDef& panel) {
    std::string out;
    const std::string& title = panel.title.empty() ? panel.id : panel.title;
    out.reserve(title.size() + 14 + gameId.size() + 1 + panel.id.size());
    out.append(title);
    out.append("###pack_panel:");
    out.append(gameId);
    out.push_back(':');
    out.append(panel.id);
    return out;
}
