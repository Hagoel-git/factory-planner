#include "core/graph/GraphLayout.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <numeric>
#include <queue>
#include <unordered_map>
#include <unordered_set>

#include "core/data/NodeEvaluator.h"
#include "core/graph/FactoryGraph.h"
#include "core/graph/FactorySolver.h"
#include "core/graph/GridSnap.h"
#include "core/graph/SubgraphView.h"

namespace {

constexpr float kPinAlignEps = 1.0f;
constexpr float kParallelWireOffset = 10.0f;
constexpr float kLoopClearanceX = 22.0f;
constexpr float kLoopClearanceY = 28.0f;
constexpr float kLoopLaneStrideX = 12.0f;
constexpr float kLoopLaneStrideY = 14.0f;
constexpr float kChannelEdgePaddingX = 18.0f;
constexpr float kMaxSelectionNudgeDist = 600.0f;
constexpr int kMaxCrossingSweeps = 24;
constexpr int kMaxStagnantSweeps = 4;
constexpr int kMaxTransposePasses = 4;
constexpr size_t kTwoSeedVertexLimit = 250;

// ============================================================================
// Geometry & Pin Extraction Helpers
// ============================================================================

struct PinAnchorInfo {
    float local_y = 0.0f;
    uint32_t order = 0;
    uint32_t count = 1;
};

struct PortLookupKey {
    LayoutItemKind kind = LayoutItemKind::RealNode;
    uint64_t owner_id = 0;
    uint64_t port_id = 0;       // RealNode port_id or BoundaryPortal peer_port_id
    std::string resource_key;   // SubgraphCard proxy pin resource_key
    bool is_output = false;

    bool operator==(const PortLookupKey&) const = default;
};

struct PortLookupKeyHash {
    std::size_t operator()(const PortLookupKey& k) const noexcept {
        auto combine = [](std::size_t& seed, std::size_t h) noexcept {
            seed ^= h + 0x9e3779b97f4a7c15ULL + (seed << 6) + (seed >> 2);
        };
        std::size_t seed = std::hash<uint8_t>{}(static_cast<uint8_t>(k.kind));
        combine(seed, std::hash<uint64_t>{}(k.owner_id));
        combine(seed, std::hash<uint64_t>{}(k.port_id));
        combine(seed, std::hash<std::string>{}(k.resource_key));
        combine(seed, std::hash<bool>{}(k.is_output));
        return seed;
    }
};

bool nodeSideHasConstraintGlyphLocal(const FactoryGraph& graph, const Node& node, bool isInput) {
    const auto& portIds = isInput ? node.input_ports : node.output_ports;
    for (uint64_t pid : portIds) {
        const Port* p = graph.getPort(pid);
        if (!p || !p->active) continue;
        if (!p->constraint_expr_error.empty() ||
            p->user_constraint >= 0.0 ||
            p->constraint_mode == ConstraintMode::PUSH) {
            return true;
        }
    }
    return false;
}

bool subgraphSideHasConstraintGlyphLocal(const SubgraphCardView& card, bool isInput) {
    const auto& pins = isInput ? card.input_pins : card.output_pins;
    for (const ProxyPinView& p : pins) {
        if (p.has_constraint || p.has_formula_error) {
            return true;
        }
    }
    return false;
}

inline Rect makeNodeRect(Vec2 pos, Vec2 size, float pad = 0.0f) {
    return Rect{pos.x - pad, pos.y - pad, pos.x + size.x + pad, pos.y + size.y + pad};
}

inline bool rectsStrictlyOverlap(const Rect& a, const Rect& b) {
    return a.min.x < b.max.x && a.max.x > b.min.x &&
           a.min.y < b.max.y && a.max.y > b.min.y;
}

inline int64_t quantizeKey(double v, double scale = 1000.0) {
    if (!std::isfinite(v)) return 0;
    const double clamped = std::clamp(v * scale, -4.0e15, 4.0e15);
    return static_cast<int64_t>(std::llround(clamped));
}

inline float snapCoord(float v, float step) {
    if (step <= 0.0f) return v;
    return std::round(v / step) * step;
}

// ============================================================================
// Fenwick Tree for O(E log P) Exact Bilayer Crossing Counting
// ============================================================================

class FenwickTree {
public:
    explicit FenwickTree(size_t n) : m_tree(n + 1, 0) {}

    void add(size_t idx1Based, uint64_t delta) {
        for (; idx1Based < m_tree.size(); idx1Based += idx1Based & (~idx1Based + 1)) {
            m_tree[idx1Based] += delta;
        }
    }

    uint64_t sum(size_t idx1Based) const {
        uint64_t res = 0;
        for (; idx1Based > 0; idx1Based &= (idx1Based - 1)) {
            res += m_tree[idx1Based];
        }
        return res;
    }

private:
    std::vector<uint64_t> m_tree;
};

// ============================================================================
// Component-Level Working Structures
// ============================================================================

struct DiEdge {
    uint32_t id = 0;
    uint32_t orig_u = 0;        // Component-local node index
    uint32_t orig_v = 0;
    uint32_t dag_u = 0;         // Working DAG direction (swapped if reversed)
    uint32_t dag_v = 0;
    bool is_reversed = false;
    double total_flow = 0.0;
    double weight = 1.0;        // wire_indices.size()
    std::vector<uint32_t> wire_indices; // Indices into global LayoutEdge array
};

struct ExtAnchorHint {
    Vec2 anchor_center{0.0f, 0.0f};
    bool is_incoming = true; // true = unselected -> selected, false = selected -> unselected
};

struct CompContext {
    std::vector<uint32_t> global_nodes; // compNodeIdx -> global LayoutNode index
    std::vector<DiEdge> di_edges;
    std::vector<uint32_t> self_loops;   // global LayoutEdge indices
    std::vector<std::vector<ExtAnchorHint>> ext_anchors; // per compNodeIdx
    float pre_bbox_center_y = 0.0f;
    LayoutItemKey min_key{};

    // Outputs of pipeline stages (in component-local coordinates before packing)
    std::vector<Vec2> node_pos;
    std::vector<uint32_t> node_layer;
    std::vector<std::pair<uint32_t, std::vector<Vec2>>> wire_waypoints; // (globalEdgeIdx, waypoints)
    Rect local_bounds{};
    size_t reversed_edges = 0;
    size_t final_crossings = 0;
    size_t layer_count = 1;
};

// ============================================================================
// Stage 1: Tarjan SCC + Domain-Weighted Eades-Lin-Smyth Greedy FAS
// ============================================================================

void runCycleRemoval(
    const std::vector<LayoutNode>& allNodes,
    CompContext& comp,
    Vec2 selectionCenter) {
    const uint32_t n = static_cast<uint32_t>(comp.global_nodes.size());
    if (n <= 1 || comp.di_edges.empty()) {
        return;
    }

    // Build adjacency list over original directed edges
    std::vector<std::vector<uint32_t>> outEdges(n);
    std::vector<std::vector<uint32_t>> inEdges(n);
    for (uint32_t ei = 0; ei < comp.di_edges.size(); ++ei) {
        const auto& e = comp.di_edges[ei];
        outEdges[e.orig_u].push_back(ei);
        inEdges[e.orig_v].push_back(ei);
    }

    // 1. Tarjan's SCC (iterative to be stack-safe on huge graphs)
    std::vector<int> index(n, -1);
    std::vector<int> lowlink(n, 0);
    std::vector<uint8_t> onStack(n, 0);
    std::vector<uint32_t> tarjanStack;
    tarjanStack.reserve(n);
    std::vector<int> sccId(n, -1);
    std::vector<std::vector<uint32_t>> sccs;
    int nextIndex = 0;

    struct Frame {
        uint32_t v = 0;
        size_t edgeIdx = 0;
    };
    std::vector<Frame> callStack;
    callStack.reserve(n);

    for (uint32_t start = 0; start < n; ++start) {
        if (index[start] != -1) continue;
        index[start] = lowlink[start] = nextIndex++;
        tarjanStack.push_back(start);
        onStack[start] = 1;
        callStack.push_back(Frame{start, 0});

        while (!callStack.empty()) {
            Frame& top = callStack.back();
            const uint32_t v = top.v;
            if (top.edgeIdx < outEdges[v].size()) {
                const uint32_t w = comp.di_edges[outEdges[v][top.edgeIdx++]].orig_v;
                if (index[w] == -1) {
                    index[w] = lowlink[w] = nextIndex++;
                    tarjanStack.push_back(w);
                    onStack[w] = 1;
                    callStack.push_back(Frame{w, 0});
                } else if (onStack[w]) {
                    lowlink[v] = std::min(lowlink[v], index[w]);
                }
            } else {
                if (lowlink[v] == index[v]) {
                    const int cid = static_cast<int>(sccs.size());
                    sccs.emplace_back();
                    while (true) {
                        const uint32_t w = tarjanStack.back();
                        tarjanStack.pop_back();
                        onStack[w] = 0;
                        sccId[w] = cid;
                        sccs.back().push_back(w);
                        if (w == v) break;
                    }
                }
                callStack.pop_back();
                if (!callStack.empty()) {
                    const uint32_t parent = callStack.back().v;
                    lowlink[parent] = std::min(lowlink[parent], lowlink[v]);
                }
            }
        }
    }

    // Check if any nontrivial SCC exists
    bool hasNontrivialScc = false;
    for (const auto& scc : sccs) {
        if (scc.size() > 1) {
            hasNontrivialScc = true;
            break;
        }
    }
    if (!hasNontrivialScc) {
        return;
    }

    // 2. Boundary-distance polarity BFS (d_src and d_snk)
    constexpr uint32_t kInfDist = std::numeric_limits<uint32_t>::max() / 2;
    std::vector<uint32_t> dSrc(n, kInfDist);
    std::vector<uint32_t> dSnk(n, kInfDist);

    {
        std::queue<uint32_t> q;
        for (uint32_t v = 0; v < n; ++v) {
            const LayoutNode& ln = allNodes[comp.global_nodes[v]];
            bool isSeed = ln.is_source_affinity || inEdges[v].empty();
            if (!isSeed) {
                for (const auto& h : comp.ext_anchors[v]) {
                    if (h.is_incoming && h.anchor_center.x < selectionCenter.x) {
                        isSeed = true;
                        break;
                    }
                }
            }
            if (isSeed) {
                dSrc[v] = 0;
                q.push(v);
            }
        }
        while (!q.empty()) {
            const uint32_t u = q.front();
            q.pop();
            for (uint32_t ei : outEdges[u]) {
                const uint32_t v = comp.di_edges[ei].orig_v;
                if (dSrc[v] == kInfDist) {
                    dSrc[v] = dSrc[u] + 1;
                    q.push(v);
                }
            }
        }
    }

    {
        std::queue<uint32_t> q;
        for (uint32_t v = 0; v < n; ++v) {
            const LayoutNode& ln = allNodes[comp.global_nodes[v]];
            bool isSeed = ln.is_sink_affinity || outEdges[v].empty();
            if (!isSeed) {
                for (const auto& h : comp.ext_anchors[v]) {
                    if (!h.is_incoming && h.anchor_center.x > selectionCenter.x) {
                        isSeed = true;
                        break;
                    }
                }
            }
            if (isSeed) {
                dSnk[v] = 0;
                q.push(v);
            }
        }
        while (!q.empty()) {
            const uint32_t v = q.front();
            q.pop();
            for (uint32_t ei : inEdges[v]) {
                const uint32_t u = comp.di_edges[ei].orig_u;
                if (dSnk[u] == kInfDist) {
                    dSnk[u] = dSnk[v] + 1;
                    q.push(u);
                }
            }
        }
    }

    // Propagate constrained-source provenance through trivial (acyclic) upstream nodes so
    // `ConstrainedSource -> Preprocess -> SCC_Entry` still marks SCC_Entry as a primary entry,
    // without leaking across nontrivial cycles.
    std::vector<uint8_t> constrainedUpstream(n, 0);
    {
        std::queue<uint32_t> q;
        for (uint32_t v = 0; v < n; ++v) {
            if (allNodes[comp.global_nodes[v]].is_constrained_source) {
                constrainedUpstream[v] = 1;
                if (sccs[sccId[v]].size() == 1) {
                    q.push(v);
                }
            }
        }
        while (!q.empty()) {
            const uint32_t u = q.front();
            q.pop();
            for (uint32_t ei : outEdges[u]) {
                const uint32_t v = comp.di_edges[ei].orig_v;
                if (sccId[v] == sccId[u]) continue;
                if (sccs[sccId[v]].size() == 1 && !constrainedUpstream[v]) {
                    constrainedUpstream[v] = 1;
                    q.push(v);
                }
            }
        }
    }

    // 3. Eades-Lin-Smyth weighted greedy FAS per nontrivial SCC
    for (int cid = 0; cid < static_cast<int>(sccs.size()); ++cid) {
        auto& verts = sccs[cid];
        if (verts.size() <= 1) continue;

        std::sort(verts.begin(), verts.end(), [&](uint32_t a, uint32_t b) {
            return allNodes[comp.global_nodes[a]].key < allNodes[comp.global_nodes[b]].key;
        });

        std::unordered_map<uint32_t, uint32_t> localIdx;
        localIdx.reserve(verts.size());
        for (uint32_t i = 0; i < verts.size(); ++i) {
            localIdx[verts[i]] = i;
        }

        const uint32_t k = static_cast<uint32_t>(verts.size());
        // Classify SCC entry points into two tiers:
        //   Tier 2 (primary): explicitly constrained input (constrained ResourceSource /
        //     constrained 0-input extractor / incoming BoundaryPortal / constrained unwired input
        //     pin, or a left-side external anchor in Selection mode).
        //   Tier 1 (unconstrained fresh-dominant fallback): ONLY used when the SCC has NO Tier-2
        //     primary entry, and only for nodes whose external raw source flow clearly outweighs
        //     recycled intra-SCC input flow (so unconstrained reagent makeup feeds like Chlorine /
        //     Oxygen / Water do not yank recycled reagent loops to the far left).
        std::vector<uint8_t> isPrimaryEntry(k, 0);
        std::vector<uint8_t> hasUnconstrainedSourceIn(k, 0);
        std::vector<double> extSourceFlow(k, 0.0);
        std::vector<double> intraInFlow(k, 0.0);
        std::vector<uint32_t> extSourceEdges(k, 0);
        std::vector<uint32_t> intraInEdges(k, 0);
        bool sccHasPrimaryEntry = false;

        for (uint32_t vLocal = 0; vLocal < k; ++vLocal) {
            const uint32_t v = verts[vLocal];
            if (allNodes[comp.global_nodes[v]].has_constrained_unwired_input) {
                isPrimaryEntry[vLocal] = 1;
            }
            for (uint32_t ei : inEdges[v]) {
                const DiEdge& e = comp.di_edges[ei];
                const uint32_t u = e.orig_u;
                if (sccId[u] == cid) {
                    intraInFlow[vLocal] += std::max(0.0, e.total_flow);
                    intraInEdges[vLocal] += 1;
                } else {
                    if (constrainedUpstream[u]) {
                        isPrimaryEntry[vLocal] = 1;
                    }
                    if (allNodes[comp.global_nodes[u]].is_source_affinity) {
                        if (!constrainedUpstream[u]) {
                            hasUnconstrainedSourceIn[vLocal] = 1;
                        }
                        extSourceFlow[vLocal] += std::max(0.0, e.total_flow);
                        extSourceEdges[vLocal] += 1;
                    }
                }
            }
            if (!isPrimaryEntry[vLocal]) {
                for (const auto& h : comp.ext_anchors[v]) {
                    if (h.is_incoming && h.anchor_center.x < selectionCenter.x) {
                        isPrimaryEntry[vLocal] = 1;
                        break;
                    }
                }
            }
            if (isPrimaryEntry[vLocal]) {
                sccHasPrimaryEntry = true;
            }
        }

        std::vector<uint8_t> entryTier(k, 0);
        for (uint32_t vLocal = 0; vLocal < k; ++vLocal) {
            if (isPrimaryEntry[vLocal]) {
                entryTier[vLocal] = 2;
            } else if (!sccHasPrimaryEntry && hasUnconstrainedSourceIn[vLocal]) {
                const double totalIn = extSourceFlow[vLocal] + intraInFlow[vLocal];
                if (totalIn > 1e-9) {
                    if (extSourceFlow[vLocal] > intraInFlow[vLocal] + 1e-9) {
                        entryTier[vLocal] = 1;
                    }
                } else if (extSourceEdges[vLocal] >= intraInEdges[vLocal]) {
                    entryTier[vLocal] = 1;
                }
            }
        }

        std::vector<std::vector<std::pair<uint32_t, double>>> kOut(k);
        std::vector<std::vector<std::pair<uint32_t, double>>> kIn(k);
        std::vector<uint32_t> activeOutDeg(k, 0);
        std::vector<uint32_t> activeInDeg(k, 0);
        std::vector<double> activeOutW(k, 0.0);
        std::vector<double> activeInW(k, 0.0);
        std::vector<uint32_t> intraEdgeIndices;

        for (uint32_t uLocal = 0; uLocal < k; ++uLocal) {
            const uint32_t u = verts[uLocal];
            for (uint32_t ei : outEdges[u]) {
                const DiEdge& e = comp.di_edges[ei];
                if (sccId[e.orig_v] != cid) continue;
                const uint32_t vLocal = localIdx[e.orig_v];
                const double flowTerm = 0.5 * std::log10(1.0 + std::max(0.0, e.total_flow));
                const double srcTerm = (dSrc[u] < kInfDist && dSrc[u] < dSrc[e.orig_v]) ? 0.5 : 0.0;
                const double snkTerm = (dSnk[e.orig_v] < kInfDist && dSnk[u] > dSnk[e.orig_v]) ? 0.5 : 0.0;
                // Returning from deeper inside the SCC back into a higher-tier entry node is a
                // recycling feedback arc — down-weight it so primary inputs stay on the left.
                double returnPenalty = 1.0;
                if (entryTier[vLocal] > entryTier[uLocal]) {
                    returnPenalty = (entryTier[vLocal] >= 2) ? 0.20 : 0.40;
                }
                const double wFwd = e.weight * returnPenalty * (1.0 + flowTerm + srcTerm + snkTerm);
                kOut[uLocal].emplace_back(vLocal, wFwd);
                kIn[vLocal].emplace_back(uLocal, wFwd);
                activeOutDeg[uLocal]++;
                activeInDeg[vLocal]++;
                activeOutW[uLocal] += wFwd;
                activeInW[vLocal] += wFwd;
                intraEdgeIndices.push_back(ei);
            }
        }

        std::vector<uint8_t> removed(k, 0);
        uint32_t remaining = k;
        std::vector<uint32_t> s1;
        std::vector<uint32_t> s2;
        s1.reserve(k);
        s2.reserve(k);

        auto removeVertex = [&](uint32_t uLocal) {
            removed[uLocal] = 1;
            --remaining;
            for (const auto& [vLocal, w] : kOut[uLocal]) {
                if (!removed[vLocal]) {
                    activeInDeg[vLocal]--;
                    activeInW[vLocal] -= w;
                }
            }
            for (const auto& [pLocal, w] : kIn[uLocal]) {
                if (!removed[pLocal]) {
                    activeOutDeg[pLocal]--;
                    activeOutW[pLocal] -= w;
                }
            }
        };

        while (remaining > 0) {
            // Remove all sinks
            bool progressed = true;
            while (progressed && remaining > 0) {
                progressed = false;
                for (uint32_t i = 0; i < k; ++i) {
                    if (!removed[i] && activeOutDeg[i] == 0) {
                        removeVertex(i);
                        s2.push_back(i); // Will be reversed before appending to s1
                        progressed = true;
                    }
                }
            }
            // Remove all sources
            progressed = true;
            while (progressed && remaining > 0) {
                progressed = false;
                for (uint32_t i = 0; i < k; ++i) {
                    if (!removed[i] && activeInDeg[i] == 0) {
                        removeVertex(i);
                        s1.push_back(i);
                        progressed = true;
                    }
                }
            }
            if (remaining == 0) break;

            // Choose vertex maximizing (out_w - in_w + entryBonus) so constrained/primary entry
            // machines anchor the left side of cyclic production lines (tie-break: smaller d_src, then key).
            uint32_t best = k;
            double bestScore = -std::numeric_limits<double>::infinity();
            for (uint32_t i = 0; i < k; ++i) {
                if (removed[i]) continue;
                const double entryBonus = (entryTier[i] >= 2) ? 6.0 : ((entryTier[i] == 1) ? 2.0 : 0.0);
                const double score = (activeOutW[i] - activeInW[i]) + entryBonus;
                bool take = false;
                if (best == k) {
                    take = true;
                } else if (score > bestScore + 1e-9) {
                    take = true;
                } else if (std::abs(score - bestScore) <= 1e-9) {
                    const uint32_t dCur = dSrc[verts[i]];
                    const uint32_t dBest = dSrc[verts[best]];
                    if (dCur < dBest) {
                        take = true;
                    } else if (dCur == dBest &&
                               allNodes[comp.global_nodes[verts[i]]].key <
                                   allNodes[comp.global_nodes[verts[best]]].key) {
                        take = true;
                    }
                }
                if (take) {
                    best = i;
                    bestScore = score;
                }
            }
            removeVertex(best);
            s1.push_back(best);
        }

        std::vector<uint32_t> orderPos(k, 0);
        uint32_t pos = 0;
        for (uint32_t vLocal : s1) {
            orderPos[vLocal] = pos++;
        }
        for (auto it = s2.rbegin(); it != s2.rend(); ++it) {
            orderPos[*it] = pos++;
        }

        for (uint32_t ei : intraEdgeIndices) {
            DiEdge& e = comp.di_edges[ei];
            const uint32_t pu = orderPos[localIdx[e.orig_u]];
            const uint32_t pv = orderPos[localIdx[e.orig_v]];
            if (pu > pv) {
                e.is_reversed = true;
                std::swap(e.dag_u, e.dag_v);
                comp.reversed_edges += e.wire_indices.size();
            }
        }
    }
}

// ============================================================================
// Stage 2: Gansner-Koutsofios-North-Vo (1993) Network Simplex Layer Assignment
// ============================================================================

struct NsEdge {
    uint32_t u = 0;
    uint32_t v = 0;
    double weight = 1.0;
    bool in_tree = false;
};

void runNetworkSimplex(
    uint32_t numVerts,
    std::vector<NsEdge>& edges,
    std::vector<int>& ranks) {
    ranks.assign(numVerts, 0);
    if (numVerts <= 1 || edges.empty()) {
        return;
    }

    // 1. Initial feasible ranking via Kahn topological longest path
    std::vector<std::vector<uint32_t>> outAdj(numVerts);
    std::vector<uint32_t> inDeg(numVerts, 0);
    for (uint32_t ei = 0; ei < edges.size(); ++ei) {
        outAdj[edges[ei].u].push_back(ei);
        inDeg[edges[ei].v]++;
    }

    std::queue<uint32_t> q;
    for (uint32_t v = 0; v < numVerts; ++v) {
        if (inDeg[v] == 0) {
            q.push(v);
        }
    }
    while (!q.empty()) {
        const uint32_t u = q.front();
        q.pop();
        for (uint32_t ei : outAdj[u]) {
            const uint32_t v = edges[ei].v;
            ranks[v] = std::max(ranks[v], ranks[u] + 1);
            if (--inDeg[v] == 0) {
                q.push(v);
            }
        }
    }

    // Precompute per-vertex net edge weight: out_weight - in_weight (constant across pivots!)
    std::vector<double> vertexNetFlow(numVerts, 0.0);
    for (const auto& e : edges) {
        vertexNetFlow[e.u] += e.weight;
        vertexNetFlow[e.v] -= e.weight;
    }

    // Undirected adjacency for tight-tree traversal
    std::vector<std::vector<uint32_t>> incident(numVerts);
    for (uint32_t ei = 0; ei < edges.size(); ++ei) {
        incident[edges[ei].u].push_back(ei);
        incident[edges[ei].v].push_back(ei);
    }

    // 2. Build initial feasible tight spanning tree (Gansner et al. 1993, feasible_tree)
    std::vector<uint8_t> inTreeVert(numVerts, 0);
    std::vector<uint32_t> treeVerts;
    treeVerts.reserve(numVerts);
    uint32_t treeCount = 0;

    auto expandTight = [&](uint32_t seed) {
        std::queue<uint32_t> tq;
        if (!inTreeVert[seed]) {
            inTreeVert[seed] = 1;
            treeVerts.push_back(seed);
            ++treeCount;
        }
        tq.push(seed);
        while (!tq.empty()) {
            const uint32_t x = tq.front();
            tq.pop();
            for (uint32_t ei : incident[x]) {
                NsEdge& e = edges[ei];
                const uint32_t y = (e.u == x) ? e.v : e.u;
                if (inTreeVert[y]) continue;
                const int slack = ranks[e.v] - ranks[e.u] - 1;
                if (slack == 0) {
                    e.in_tree = true;
                    inTreeVert[y] = 1;
                    treeVerts.push_back(y);
                    ++treeCount;
                    tq.push(y);
                }
            }
        }
    };

    expandTight(0);
    while (treeCount < numVerts) {
        uint32_t bestEdge = static_cast<uint32_t>(edges.size());
        int bestSlack = std::numeric_limits<int>::max();
        for (uint32_t ei = 0; ei < edges.size(); ++ei) {
            const NsEdge& e = edges[ei];
            const bool uIn = inTreeVert[e.u] != 0;
            const bool vIn = inTreeVert[e.v] != 0;
            if (uIn == vIn) continue;
            const int slack = ranks[e.v] - ranks[e.u] - 1;
            if (slack < bestSlack) {
                bestSlack = slack;
                bestEdge = ei;
            }
        }
        if (bestEdge == edges.size()) {
            // Disconnected vertex (should not happen inside a single WCC, defensive fallback)
            for (uint32_t v = 0; v < numVerts; ++v) {
                if (!inTreeVert[v]) {
                    expandTight(v);
                    break;
                }
            }
            continue;
        }

        const NsEdge& e = edges[bestEdge];
        const int delta = (inTreeVert[e.u] != 0) ? bestSlack : -bestSlack;
        if (delta != 0) {
            for (uint32_t tv : treeVerts) {
                ranks[tv] += delta;
            }
        }
        edges[bestEdge].in_tree = true;
        const uint32_t newVert = (inTreeVert[e.u] != 0) ? e.v : e.u;
        expandTight(newVert);
    }

    // 3. Spanning tree metadata (low, lim, parent, parent_edge, cut values)
    std::vector<uint32_t> parent(numVerts, numVerts);
    std::vector<uint32_t> parentEdge(numVerts, static_cast<uint32_t>(edges.size()));
    std::vector<uint32_t> low(numVerts, 0);
    std::vector<uint32_t> lim(numVerts, 0);
    std::vector<double> cutValue(edges.size(), 0.0);
    std::vector<uint32_t> treeEdgeList;
    treeEdgeList.reserve(numVerts);
    std::vector<std::vector<std::pair<uint32_t, uint32_t>>> treeAdj(numVerts);
    std::vector<double> subtreeNetFlow(numVerts, 0.0);
    std::vector<uint8_t> visited(numVerts, 0);
    struct DfsFrame {
        uint32_t v = 0;
        size_t childIdx = 0;
    };
    std::vector<DfsFrame> st;
    st.reserve(numVerts);

    auto rebuildTreeAndCuts = [&]() {
        for (auto& adj : treeAdj) adj.clear();
        treeEdgeList.clear();
        for (uint32_t ei = 0; ei < edges.size(); ++ei) {
            if (edges[ei].in_tree) {
                treeEdgeList.push_back(ei);
                treeAdj[edges[ei].u].emplace_back(edges[ei].v, ei);
                treeAdj[edges[ei].v].emplace_back(edges[ei].u, ei);
            }
        }

        std::fill(parent.begin(), parent.end(), numVerts);
        std::fill(parentEdge.begin(), parentEdge.end(), static_cast<uint32_t>(edges.size()));
        std::fill(subtreeNetFlow.begin(), subtreeNetFlow.end(), 0.0);
        std::fill(visited.begin(), visited.end(), 0);
        st.clear();
        uint32_t timer = 1;

        for (uint32_t root = 0; root < numVerts; ++root) {
            if (visited[root]) continue;
            visited[root] = 1;
            low[root] = timer;
            subtreeNetFlow[root] = vertexNetFlow[root];
            st.push_back(DfsFrame{root, 0});

            while (!st.empty()) {
                DfsFrame& top = st.back();
                const uint32_t v = top.v;
                if (top.childIdx < treeAdj[v].size()) {
                    const auto [nxt, ei] = treeAdj[v][top.childIdx++];
                    if (visited[nxt]) continue;
                    visited[nxt] = 1;
                    parent[nxt] = v;
                    parentEdge[nxt] = ei;
                    low[nxt] = timer;
                    subtreeNetFlow[nxt] = vertexNetFlow[nxt];
                    st.push_back(DfsFrame{nxt, 0});
                } else {
                    lim[v] = timer++;
                    const uint32_t p = parent[v];
                    if (p != numVerts) {
                        const uint32_t pe = parentEdge[v];
                        // If pe is directed v -> p, subtree(v) is the tail component: cut = +netFlow
                        // If pe is directed p -> v, subtree(v) is the head component: cut = -netFlow
                        const bool subtreeIsTail = (edges[pe].u == v);
                        cutValue[pe] = subtreeIsTail ? subtreeNetFlow[v] : -subtreeNetFlow[v];
                        subtreeNetFlow[p] += subtreeNetFlow[v];
                    }
                    st.pop_back();
                }
            }
        }
    };

    auto inSubtree = [&](uint32_t x, uint32_t subRoot) -> bool {
        return low[subRoot] <= lim[x] && lim[x] <= lim[subRoot];
    };

    rebuildTreeAndCuts();

    // 4. Network Simplex pivot loop (with degenerate-pivot safeguard)
    const size_t maxPivots = std::min<size_t>(4u * (numVerts + edges.size()), 50000u);
    const size_t maxZeroSlackStreak = std::max<size_t>(64u, numVerts / 2u);
    size_t zeroSlackStreak = 0;
    size_t searchStart = 0;

    for (size_t pivot = 0; pivot < maxPivots; ++pivot) {
        if (treeEdgeList.empty()) break;
        uint32_t leaveEdge = static_cast<uint32_t>(edges.size());
        const size_t tc = treeEdgeList.size();
        for (size_t offset = 0; offset < tc; ++offset) {
            const size_t idx = (searchStart + offset) % tc;
            const uint32_t ei = treeEdgeList[idx];
            if (cutValue[ei] < -1e-9) {
                leaveEdge = ei;
                searchStart = (idx + 1) % tc;
                break;
            }
        }
        if (leaveEdge == edges.size()) {
            break; // Optimal!
        }

        const NsEdge& le = edges[leaveEdge];
        const bool headIsSubtree = (parent[le.v] == le.u);
        const uint32_t child = headIsSubtree ? le.v : le.u;

        // Find non-tree edge crossing from head component to tail component with minimum slack
        uint32_t enterEdge = static_cast<uint32_t>(edges.size());
        int bestSlack = std::numeric_limits<int>::max();
        for (uint32_t ei = 0; ei < edges.size(); ++ei) {
            if (edges[ei].in_tree) continue;
            const NsEdge& f = edges[ei];
            const bool aIn = inSubtree(f.u, child);
            const bool bIn = inSubtree(f.v, child);
            const bool headToTail = headIsSubtree ? (aIn && !bIn) : (!aIn && bIn);
            if (!headToTail) continue;
            const int slack = ranks[f.v] - ranks[f.u] - 1;
            if (slack < bestSlack) {
                bestSlack = slack;
                enterEdge = ei;
                if (bestSlack == 0) break;
            }
        }
        if (enterEdge == edges.size()) {
            break;
        }

        // Exchange leaveEdge <-> enterEdge and shift subtree ranks by signed slack
        edges[leaveEdge].in_tree = false;
        edges[enterEdge].in_tree = true;

        if (bestSlack == 0) {
            if (++zeroSlackStreak > maxZeroSlackStreak) {
                break;
            }
        } else {
            zeroSlackStreak = 0;
            const int rankShift = headIsSubtree ? bestSlack : -bestSlack;
            for (uint32_t x = 0; x < numVerts; ++x) {
                if (inSubtree(x, child)) {
                    ranks[x] += rankShift;
                }
            }
        }

        rebuildTreeAndCuts();
    }
}

void runLayerAssignment(
    const std::vector<LayoutNode>& allNodes,
    CompContext& comp) {
    const uint32_t n = static_cast<uint32_t>(comp.global_nodes.size());
    comp.node_layer.assign(n, 0);
    if (n <= 1) {
        comp.layer_count = 1;
        return;
    }

    bool hasLeftPinned = false;
    bool hasRightPinned = false;
    for (uint32_t v = 0; v < n; ++v) {
        const LayoutNode& ln = allNodes[comp.global_nodes[v]];
        if (ln.pin_to_left_border) hasLeftPinned = true;
        if (ln.pin_to_right_border) hasRightPinned = true;
    }

    // Map component vertices to Network Simplex vertices, merging left-pinned into vLeft
    // and right-pinned into vRight so all incoming portals sit strictly at layer 0 and
    // outgoing portals strictly at layer L_max without distorting edge-span weights.
    std::vector<uint32_t> nsIndex(n, 0);
    uint32_t nsCount = 0;
    uint32_t vLeft = 0;
    uint32_t vRight = 0;
    if (hasLeftPinned) {
        vLeft = nsCount++;
    }
    for (uint32_t v = 0; v < n; ++v) {
        const LayoutNode& ln = allNodes[comp.global_nodes[v]];
        if (ln.pin_to_left_border) {
            nsIndex[v] = vLeft;
        } else if (ln.pin_to_right_border) {
            // Assigned below
        } else {
            nsIndex[v] = nsCount++;
        }
    }
    if (hasRightPinned) {
        vRight = nsCount++;
        for (uint32_t v = 0; v < n; ++v) {
            if (allNodes[comp.global_nodes[v]].pin_to_right_border) {
                nsIndex[v] = vRight;
            }
        }
    }

    std::vector<NsEdge> nsEdges;
    nsEdges.reserve(comp.di_edges.size() + n);
    std::vector<uint32_t> nsInDeg(nsCount, 0);
    std::vector<uint32_t> nsOutDeg(nsCount, 0);

    for (const auto& e : comp.di_edges) {
        const uint32_t u = nsIndex[e.dag_u];
        const uint32_t v = nsIndex[e.dag_v];
        if (u == v) continue;
        const double w = e.is_reversed ? (0.25 * e.weight) : e.weight;
        nsEdges.push_back(NsEdge{u, v, w, false});
        nsOutDeg[u]++;
        nsInDeg[v]++;
    }

    // Add zero-weight structural border constraints so all non-pinned nodes sit strictly between borders
    if (hasLeftPinned) {
        for (uint32_t v = 0; v < nsCount; ++v) {
            if (v == vLeft) continue;
            if (nsInDeg[v] == 0) {
                nsEdges.push_back(NsEdge{vLeft, v, 0.0, false});
                nsOutDeg[vLeft]++;
                nsInDeg[v]++;
            }
        }
    }
    if (hasRightPinned) {
        for (uint32_t v = 0; v < nsCount; ++v) {
            if (v == vRight) continue;
            if (nsOutDeg[v] == 0) {
                nsEdges.push_back(NsEdge{v, vRight, 0.0, false});
                nsOutDeg[v]++;
                nsInDeg[vRight]++;
            }
        }
    }

    std::vector<int> nsRanks;
    runNetworkSimplex(nsCount, nsEdges, nsRanks);

    int minRank = std::numeric_limits<int>::max();
    int maxRank = std::numeric_limits<int>::min();
    for (uint32_t v = 0; v < n; ++v) {
        const int r = nsRanks[nsIndex[v]];
        minRank = std::min(minRank, r);
        maxRank = std::max(maxRank, r);
    }
    if (minRank > maxRank) {
        minRank = maxRank = 0;
    }

    const uint32_t numLayers = static_cast<uint32_t>(maxRank - minRank + 1);
    std::vector<uint32_t> layerCounts(numLayers, 0);
    for (uint32_t v = 0; v < n; ++v) {
        comp.node_layer[v] = static_cast<uint32_t>(nsRanks[nsIndex[v]] - minRank);
        layerCounts[comp.node_layer[v]]++;
    }

    // Leaf/cut-zero balancing: for interior vertices with equal incoming & outgoing weights
    // that can slide between adjacent layers without increasing total weighted span,
    // pick the least-populated layer to keep aspect ratio balanced.
    std::vector<std::vector<uint32_t>> outEdges(n), inEdges(n);
    std::vector<double> inW(n, 0.0), outW(n, 0.0);
    for (uint32_t ei = 0; ei < comp.di_edges.size(); ++ei) {
        const auto& e = comp.di_edges[ei];
        const double w = e.is_reversed ? (0.25 * e.weight) : e.weight;
        outEdges[e.dag_u].push_back(ei);
        inEdges[e.dag_v].push_back(ei);
        outW[e.dag_u] += w;
        inW[e.dag_v] += w;
    }

    for (uint32_t v = 0; v < n; ++v) {
        const LayoutNode& ln = allNodes[comp.global_nodes[v]];
        if (ln.pin_to_left_border || ln.pin_to_right_border) continue;
        if (inEdges[v].empty() || outEdges[v].empty()) continue;
        if (std::abs(inW[v] - outW[v]) > 1e-6) continue;

        uint32_t lo = hasLeftPinned ? 1u : 0u;
        uint32_t hi = hasRightPinned ? (numLayers > 1 ? numLayers - 2 : 0u) : (numLayers - 1);
        for (uint32_t ei : inEdges[v]) {
            lo = std::max(lo, comp.node_layer[comp.di_edges[ei].dag_u] + 1);
        }
        for (uint32_t ei : outEdges[v]) {
            const uint32_t dstL = comp.node_layer[comp.di_edges[ei].dag_v];
            if (dstL > 0) {
                hi = std::min(hi, dstL - 1);
            } else {
                hi = 0;
            }
        }
        if (lo >= hi) continue;

        const uint32_t curL = comp.node_layer[v];
        uint32_t bestL = curL;
        uint32_t bestPop = layerCounts[curL] - 1;
        for (uint32_t cand = lo; cand <= hi; ++cand) {
            const uint32_t pop = (cand == curL) ? (layerCounts[cand] - 1) : layerCounts[cand];
            if (pop < bestPop ||
                (pop == bestPop &&
                 std::abs(static_cast<int>(cand) - static_cast<int>(curL)) <
                     std::abs(static_cast<int>(bestL) - static_cast<int>(curL)))) {
                bestPop = pop;
                bestL = cand;
            }
        }
        if (bestL != curL) {
            layerCounts[curL]--;
            comp.node_layer[v] = bestL;
            layerCounts[bestL]++;
        }
    }

    comp.layer_count = numLayers;
}

// ============================================================================
// Expanded Layered Graph (Real Nodes + Long-Edge Dummy Vertices)
// ============================================================================

struct LVertex {
    uint32_t id = 0;
    bool is_dummy = false;
    uint32_t comp_node_idx = 0; // Valid when !is_dummy
    uint32_t di_edge_idx = 0;   // Valid when is_dummy
    uint32_t layer = 0;
    float width = 0.0f;
    float height = 0.0f;
};

struct LWirePinInfo {
    uint32_t global_edge_idx = 0;
    float dag_src_pin_y = 0.0f;     // Pin Y on left (dag_u) vertex
    float dag_dst_pin_y = 0.0f;     // Pin Y on right (dag_v) vertex
    uint32_t dag_src_pin_order = 0;
    uint32_t dag_dst_pin_order = 0;
    double flow = 0.0;
};

struct LSegment {
    uint32_t id = 0;
    uint32_t u = 0;                 // Vertex in layer i
    uint32_t v = 0;                 // Vertex in layer i + 1
    uint32_t di_edge_idx = 0;
    bool is_inner = false;          // Both u and v are dummies
    bool is_reversed = false;
    double weight = 1.0;
    double max_flow = 0.0;
    // Representative pin Y for Brandes-Kopf alignment (highest-flow wire)
    float rep_u_pin_y = 0.0f;
    float rep_v_pin_y = 0.0f;
    std::vector<LWirePinInfo> wires; // Constituent wires for exact port-aware crossing count
};

struct LayeredGraph {
    std::vector<LVertex> verts;
    std::vector<LSegment> segs;
    std::vector<std::vector<uint32_t>> layers;         // layer -> ordered vertex IDs
    std::vector<std::vector<uint32_t>> outSegs;        // vertex -> outgoing segment IDs
    std::vector<std::vector<uint32_t>> inSegs;         // vertex -> incoming segment IDs
    std::vector<std::vector<uint32_t>> channelSegs;    // channel i (between L_i and L_{i+1}) -> seg IDs
    std::vector<std::vector<uint32_t>> diEdgeDummies;  // di_edge_idx -> dummy vertex IDs in layer order
};

LayeredGraph buildLayeredGraph(
    const std::vector<LayoutNode>& allNodes,
    const std::vector<LayoutEdge>& allEdges,
    const CompContext& comp,
    const AutoLayoutOptions& options) {
    LayeredGraph lg;
    const uint32_t n = static_cast<uint32_t>(comp.global_nodes.size());
    lg.layers.resize(comp.layer_count);
    lg.diEdgeDummies.resize(comp.di_edges.size());

    // 1. Add real vertices
    lg.verts.reserve(n + comp.di_edges.size() * 2);
    for (uint32_t i = 0; i < n; ++i) {
        const LayoutNode& ln = allNodes[comp.global_nodes[i]];
        LVertex lv;
        lv.id = i;
        lv.is_dummy = false;
        lv.comp_node_idx = i;
        lv.layer = comp.node_layer[i];
        lv.width = ln.size.x;
        lv.height = ln.size.y;
        lg.verts.push_back(lv);
        lg.layers[lv.layer].push_back(lv.id);
    }

    // 2. Expand edges spanning > 1 layer with dummy corridor vertices
    for (uint32_t ei = 0; ei < comp.di_edges.size(); ++ei) {
        const DiEdge& e = comp.di_edges[ei];
        const uint32_t lu = comp.node_layer[e.dag_u];
        const uint32_t lv = comp.node_layer[e.dag_v];
        if (lv <= lu) continue;

        const float dummyH = options.dummy_height +
                             static_cast<float>(e.wire_indices.size() > 1 ? (e.wire_indices.size() - 1) : 0) *
                                 kParallelWireOffset;

        std::vector<uint32_t> chain;
        chain.reserve(lv - lu + 1);
        chain.push_back(e.dag_u);
        for (uint32_t l = lu + 1; l < lv; ++l) {
            const uint32_t did = static_cast<uint32_t>(lg.verts.size());
            LVertex dv;
            dv.id = did;
            dv.is_dummy = true;
            dv.di_edge_idx = ei;
            dv.layer = l;
            dv.width = 0.0f;
            dv.height = dummyH;
            lg.verts.push_back(dv);
            lg.layers[l].push_back(did);
            lg.diEdgeDummies[ei].push_back(did);
            chain.push_back(did);
        }
        chain.push_back(e.dag_v);

        // Build constituent wire pin metadata
        std::vector<LWirePinInfo> wireInfos;
        wireInfos.reserve(e.wire_indices.size());
        for (uint32_t wi : e.wire_indices) {
            const LayoutEdge& le = allEdges[wi];
            LWirePinInfo info;
            info.global_edge_idx = wi;
            info.flow = le.solved_flow;
            if (!e.is_reversed) {
                info.dag_src_pin_y = le.from_pin_local_y;
                info.dag_dst_pin_y = le.to_pin_local_y;
                info.dag_src_pin_order = le.from_pin_order;
                info.dag_dst_pin_order = le.to_pin_order;
            } else {
                // Reversed in working DAG: dag_u == orig_v (input pin), dag_v == orig_u (output pin)
                info.dag_src_pin_y = le.to_pin_local_y;
                info.dag_dst_pin_y = le.from_pin_local_y;
                info.dag_src_pin_order = le.to_pin_order;
                info.dag_dst_pin_order = le.from_pin_order;
            }
            wireInfos.push_back(info);
        }

        // Representative wire for pin-to-pin alignment: highest flow (tie-break: first wire)
        size_t bestWireIdx = 0;
        for (size_t k = 1; k < wireInfos.size(); ++k) {
            if (wireInfos[k].flow > wireInfos[bestWireIdx].flow + 1e-9) {
                bestWireIdx = k;
            }
        }

        for (size_t step = 0; step + 1 < chain.size(); ++step) {
            const uint32_t u = chain[step];
            const uint32_t v = chain[step + 1];
            LSegment seg;
            seg.id = static_cast<uint32_t>(lg.segs.size());
            seg.u = u;
            seg.v = v;
            seg.di_edge_idx = ei;
            seg.is_inner = lg.verts[u].is_dummy && lg.verts[v].is_dummy;
            seg.is_reversed = e.is_reversed;
            seg.weight = e.weight;
            seg.max_flow = wireInfos.empty() ? 0.0 : wireInfos[bestWireIdx].flow;
            seg.rep_u_pin_y = lg.verts[u].is_dummy
                ? (lg.verts[u].height * 0.5f)
                : wireInfos[bestWireIdx].dag_src_pin_y;
            seg.rep_v_pin_y = lg.verts[v].is_dummy
                ? (lg.verts[v].height * 0.5f)
                : wireInfos[bestWireIdx].dag_dst_pin_y;

            if (seg.is_inner) {
                // Inner segment: bundle represented by 1 dummy-to-dummy record weighted by wire count
                LWirePinInfo dw;
                dw.dag_src_pin_y = lg.verts[u].height * 0.5f;
                dw.dag_dst_pin_y = lg.verts[v].height * 0.5f;
                dw.dag_src_pin_order = 0;
                dw.dag_dst_pin_order = 0;
                seg.wires.push_back(dw);
            } else {
                seg.wires = wireInfos;
                for (auto& wi : seg.wires) {
                    if (lg.verts[u].is_dummy) {
                        wi.dag_src_pin_y = lg.verts[u].height * 0.5f;
                        wi.dag_src_pin_order = 0;
                    }
                    if (lg.verts[v].is_dummy) {
                        wi.dag_dst_pin_y = lg.verts[v].height * 0.5f;
                        wi.dag_dst_pin_order = 0;
                    }
                }
            }
            lg.segs.push_back(std::move(seg));
        }
    }

    lg.outSegs.resize(lg.verts.size());
    lg.inSegs.resize(lg.verts.size());
    lg.channelSegs.resize(comp.layer_count > 0 ? comp.layer_count - 1 : 0);
    for (uint32_t si = 0; si < lg.segs.size(); ++si) {
        const LSegment& s = lg.segs[si];
        lg.outSegs[s.u].push_back(si);
        lg.inSegs[s.v].push_back(si);
        const uint32_t ch = lg.verts[s.u].layer;
        if (ch < lg.channelSegs.size()) {
            lg.channelSegs[ch].push_back(si);
        }
    }

    return lg;
}

// ============================================================================
// Stage 3: Port-Aware Crossing Reduction (Barycenter + Fenwick + Transpose)
// ============================================================================

uint64_t countBilayerCrossings(
    const LayeredGraph& lg,
    uint32_t leftLayerIdx,
    const std::vector<uint32_t>& posInLayer) {
    if (leftLayerIdx >= lg.channelSegs.size()) return 0;
    const auto& segIds = lg.channelSegs[leftLayerIdx];
    if (segIds.size() <= 1) return 0;

    struct WireEnd {
        uint64_t leftKey = 0;
        uint64_t rightKey = 0;
        uint32_t weight = 1;
    };

    std::vector<WireEnd> items;
    items.reserve(segIds.size() * 2);
    std::vector<uint64_t> rightKeys;
    rightKeys.reserve(segIds.size() * 2);

    for (uint32_t si : segIds) {
        const LSegment& seg = lg.segs[si];
        const uint64_t pu = posInLayer[seg.u];
        const uint64_t pv = posInLayer[seg.v];
        if (seg.is_inner) {
            const uint32_t w = static_cast<uint32_t>(std::max(1.0, std::round(seg.weight)));
            const uint64_t lk = (pu << 20);
            const uint64_t rk = (pv << 20);
            items.push_back(WireEnd{lk, rk, w});
            rightKeys.push_back(rk);
        } else {
            for (const auto& wi : seg.wires) {
                const uint64_t lk = (pu << 20) | (wi.dag_src_pin_order & 0xFFFFFu);
                const uint64_t rk = (pv << 20) | (wi.dag_dst_pin_order & 0xFFFFFu);
                items.push_back(WireEnd{lk, rk, 1u});
                rightKeys.push_back(rk);
            }
        }
    }
    if (items.size() <= 1) return 0;

    std::sort(rightKeys.begin(), rightKeys.end());
    rightKeys.erase(std::unique(rightKeys.begin(), rightKeys.end()), rightKeys.end());

    // Sort by (leftKey asc, rightKey asc): wires sharing the exact same source pin never cross each other
    std::sort(items.begin(), items.end(), [](const WireEnd& a, const WireEnd& b) {
        if (a.leftKey != b.leftKey) return a.leftKey < b.leftKey;
        return a.rightKey < b.rightKey;
    });

    const size_t maxRank = rightKeys.size();
    FenwickTree bit(maxRank);
    uint64_t totalWeightSeen = 0;
    uint64_t crossings = 0;

    // Group identical leftKeys so wires fanning out from the exact same pin don't count as crossing each other
    size_t i = 0;
    while (i < items.size()) {
        size_t j = i;
        while (j < items.size() && items[j].leftKey == items[i].leftKey) {
            ++j;
        }
        // Query all items in this leftKey group against strictly earlier leftKeys
        for (size_t k = i; k < j; ++k) {
            const size_t r = static_cast<size_t>(
                std::lower_bound(rightKeys.begin(), rightKeys.end(), items[k].rightKey) - rightKeys.begin()) + 1;
            const uint64_t leqWeight = bit.sum(r);
            crossings += static_cast<uint64_t>(items[k].weight) * (totalWeightSeen - leqWeight);
        }
        // Insert all items in this leftKey group
        for (size_t k = i; k < j; ++k) {
            const size_t r = static_cast<size_t>(
                std::lower_bound(rightKeys.begin(), rightKeys.end(), items[k].rightKey) - rightKeys.begin()) + 1;
            bit.add(r, items[k].weight);
            totalWeightSeen += items[k].weight;
        }
        i = j;
    }

    return crossings;
}

uint64_t countTotalCrossings(
    const LayeredGraph& lg,
    const std::vector<uint32_t>& posInLayer) {
    uint64_t total = 0;
    for (uint32_t ch = 0; ch < lg.channelSegs.size(); ++ch) {
        total += countBilayerCrossings(lg, ch, posInLayer);
    }
    return total;
}

struct PairNeighKey {
    uint64_t key = 0;
    uint32_t weight = 1;
};

// Local pairwise crossing count between two adjacent vertices (a before b) on the same layer
uint64_t countPairCrossingsOneSide(
    const LayeredGraph& lg,
    uint32_t a,
    uint32_t b,
    bool checkRightSide,
    const std::vector<uint32_t>& posInLayer,
    std::vector<PairNeighKey>& keysA,
    std::vector<PairNeighKey>& keysB) {
    const auto& segsA = checkRightSide ? lg.outSegs[a] : lg.inSegs[a];
    const auto& segsB = checkRightSide ? lg.outSegs[b] : lg.inSegs[b];
    if (segsA.empty() || segsB.empty()) return 0;

    auto collectKeys = [&](const std::vector<uint32_t>& segIds, std::vector<PairNeighKey>& out) {
        out.clear();
        for (uint32_t si : segIds) {
            const LSegment& s = lg.segs[si];
            const uint64_t nPos = checkRightSide ? posInLayer[s.v] : posInLayer[s.u];
            if (s.is_inner) {
                const uint32_t w = static_cast<uint32_t>(std::max(1.0, std::round(s.weight)));
                out.push_back(PairNeighKey{nPos << 20, w});
            } else {
                for (const auto& wi : s.wires) {
                    const uint64_t nPin = checkRightSide ? wi.dag_dst_pin_order : wi.dag_src_pin_order;
                    out.push_back(PairNeighKey{(nPos << 20) | (nPin & 0xFFFFFu), 1u});
                }
            }
        }
    };

    collectKeys(segsA, keysA);
    collectKeys(segsB, keysB);

    uint64_t c = 0;
    for (const auto& ka : keysA) {
        for (const auto& kb : keysB) {
            if (ka.key > kb.key) {
                c += static_cast<uint64_t>(ka.weight) * static_cast<uint64_t>(kb.weight);
            }
        }
    }
    return c;
}

void runCrossingReduction(
    const std::vector<LayoutNode>& allNodes,
    CompContext& comp,
    LayeredGraph& lg) {
    if (lg.layers.size() <= 1 || lg.segs.empty()) {
        comp.final_crossings = 0;
        return;
    }

    const size_t numVerts = lg.verts.size();
    const uint32_t numLayers = static_cast<uint32_t>(lg.layers.size());

    // Precompute selection Y range for mapping external anchor Y into fractional layer rank
    float selMinY = std::numeric_limits<float>::max();
    float selMaxY = std::numeric_limits<float>::lowest();
    for (uint32_t gn : comp.global_nodes) {
        const float cy = allNodes[gn].initial_pos.y + allNodes[gn].size.y * 0.5f;
        selMinY = std::min(selMinY, cy);
        selMaxY = std::max(selMaxY, cy);
    }
    const float selSpanY = std::max(1.0f, selMaxY - selMinY);

    auto vertexKey = [&](uint32_t vid) -> std::pair<uint8_t, uint64_t> {
        const LVertex& v = lg.verts[vid];
        if (!v.is_dummy) {
            const auto& k = allNodes[comp.global_nodes[v.comp_node_idx]].key;
            return {static_cast<uint8_t>(k.kind), k.id};
        }
        return {255u, static_cast<uint64_t>(v.di_edge_idx)};
    };

    auto vertexInitialY = [&](uint32_t vid) -> float {
        const LVertex& v = lg.verts[vid];
        if (!v.is_dummy) {
            const LayoutNode& ln = allNodes[comp.global_nodes[v.comp_node_idx]];
            return ln.initial_pos.y + ln.size.y * 0.5f;
        }
        const DiEdge& de = comp.di_edges[v.di_edge_idx];
        const LayoutNode& a = allNodes[comp.global_nodes[de.dag_u]];
        const LayoutNode& b = allNodes[comp.global_nodes[de.dag_v]];
        return 0.5f * ((a.initial_pos.y + a.size.y * 0.5f) + (b.initial_pos.y + b.size.y * 0.5f));
    };

    auto runSeed = [&](bool useBfsSeed) -> std::pair<uint64_t, std::vector<std::vector<uint32_t>>> {
        std::vector<std::vector<uint32_t>> order = lg.layers;
        std::vector<uint32_t> posInLayer(numVerts, 0);

        auto refreshPositions = [&]() {
            for (uint32_t l = 0; l < numLayers; ++l) {
                for (uint32_t p = 0; p < order[l].size(); ++p) {
                    posInLayer[order[l][p]] = p;
                }
            }
        };

        if (!useBfsSeed) {
            for (uint32_t l = 0; l < numLayers; ++l) {
                std::sort(order[l].begin(), order[l].end(), [&](uint32_t a, uint32_t b) {
                    const int64_t qa = quantizeKey(vertexInitialY(a));
                    const int64_t qb = quantizeKey(vertexInitialY(b));
                    if (qa != qb) return qa < qb;
                    return vertexKey(a) < vertexKey(b);
                });
            }
        } else {
            // Deterministic BFS seed from highest-degree source vertex
            std::vector<uint32_t> bfsRank(numVerts, std::numeric_limits<uint32_t>::max());
            std::vector<uint32_t> seeds;
            seeds.reserve(numVerts);
            for (uint32_t v = 0; v < numVerts; ++v) seeds.push_back(v);
            std::sort(seeds.begin(), seeds.end(), [&](uint32_t a, uint32_t b) {
                const bool aSrc = lg.inSegs[a].empty();
                const bool bSrc = lg.inSegs[b].empty();
                if (aSrc != bSrc) return aSrc > bSrc;
                const size_t degA = lg.outSegs[a].size() + lg.inSegs[a].size();
                const size_t degB = lg.outSegs[b].size() + lg.inSegs[b].size();
                if (degA != degB) return degA > degB;
                return vertexKey(a) < vertexKey(b);
            });
            uint32_t nextRank = 0;
            std::queue<uint32_t> q;
            for (uint32_t s : seeds) {
                if (bfsRank[s] != std::numeric_limits<uint32_t>::max()) continue;
                bfsRank[s] = nextRank++;
                q.push(s);
                while (!q.empty()) {
                    const uint32_t u = q.front();
                    q.pop();
                    for (uint32_t si : lg.outSegs[u]) {
                        const uint32_t w = lg.segs[si].v;
                        if (bfsRank[w] == std::numeric_limits<uint32_t>::max()) {
                            bfsRank[w] = nextRank++;
                            q.push(w);
                        }
                    }
                    for (uint32_t si : lg.inSegs[u]) {
                        const uint32_t w = lg.segs[si].u;
                        if (bfsRank[w] == std::numeric_limits<uint32_t>::max()) {
                            bfsRank[w] = nextRank++;
                            q.push(w);
                        }
                    }
                }
            }
            for (uint32_t l = 0; l < numLayers; ++l) {
                std::sort(order[l].begin(), order[l].end(), [&](uint32_t a, uint32_t b) {
                    if (bfsRank[a] != bfsRank[b]) return bfsRank[a] < bfsRank[b];
                    return vertexKey(a) < vertexKey(b);
                });
            }
        }
        refreshPositions();

        auto sortLayerByBarycenter = [&](uint32_t l, bool fromLeft) {
            auto& layer = order[l];
            if (layer.size() <= 1) return;

            const size_t m = layer.size();
            const float layerScale = static_cast<float>(std::max<size_t>(1, m - 1));
            std::vector<double> bary(m, 0.0);
            std::vector<uint8_t> hasBary(m, 0);

            for (size_t idx = 0; idx < m; ++idx) {
                const uint32_t w = layer[idx];
                const auto& segs = fromLeft ? lg.inSegs[w] : lg.outSegs[w];
                double num = 0.0;
                double den = 0.0;

                for (uint32_t si : segs) {
                    const LSegment& seg = lg.segs[si];
                    const uint32_t neigh = fromLeft ? seg.u : seg.v;
                    const double nPos = static_cast<double>(posInLayer[neigh]);
                    const float nHeight = std::max(1.0f, lg.verts[neigh].height);
                    if (seg.is_inner) {
                        num += seg.weight * nPos;
                        den += seg.weight;
                    } else {
                        for (const auto& wi : seg.wires) {
                            const float pinY = fromLeft ? wi.dag_src_pin_y : wi.dag_dst_pin_y;
                            const double frac = std::clamp(static_cast<double>(pinY) / static_cast<double>(nHeight), 0.05, 0.95) - 0.5;
                            num += (nPos + frac);
                            den += 1.0;
                        }
                    }
                }

                // External unselected anchor hints in Selection mode
                if (!lg.verts[w].is_dummy) {
                    const auto& hints = comp.ext_anchors[lg.verts[w].comp_node_idx];
                    for (const auto& h : hints) {
                        const double normY = std::clamp(
                            static_cast<double>((h.anchor_center.y - selMinY) / selSpanY), -0.5, 1.5);
                        num += 0.5 * (normY * layerScale);
                        den += 0.5;
                    }
                }

                if (den > 0.0) {
                    bary[idx] = num / den;
                    hasBary[idx] = 1;
                }
            }

            // Vertices with no neighbors retain their relative slot interpolated between neighbors
            for (size_t idx = 0; idx < m; ++idx) {
                if (hasBary[idx]) continue;
                bary[idx] = static_cast<double>(idx);
            }

            std::vector<size_t> perm(m);
            std::iota(perm.begin(), perm.end(), 0);
            std::stable_sort(perm.begin(), perm.end(), [&](size_t ia, size_t ib) {
                const int64_t qa = quantizeKey(bary[ia], 1e6);
                const int64_t qb = quantizeKey(bary[ib], 1e6);
                if (qa != qb) {
                    return qa < qb;
                }
                return ia < ib;
            });

            std::vector<uint32_t> sorted(m);
            for (size_t i = 0; i < m; ++i) {
                sorted[i] = layer[perm[i]];
                posInLayer[sorted[i]] = static_cast<uint32_t>(i);
            }
            layer = std::move(sorted);
        };

        std::vector<PairNeighKey> scratchKeysA;
        std::vector<PairNeighKey> scratchKeysB;
        scratchKeysA.reserve(16);
        scratchKeysB.reserve(16);

        auto transposeLayer = [&](uint32_t l) {
            auto& layer = order[l];
            if (layer.size() <= 1) return;
            for (int pass = 0; pass < kMaxTransposePasses; ++pass) {
                bool improved = false;
                for (size_t j = 0; j + 1 < layer.size(); ++j) {
                    const uint32_t a = layer[j];
                    const uint32_t b = layer[j + 1];
                    uint64_t curC = 0;
                    uint64_t swapC = 0;
                    if (l > 0) {
                        curC += countPairCrossingsOneSide(lg, a, b, /*checkRightSide=*/false, posInLayer, scratchKeysA, scratchKeysB);
                        swapC += countPairCrossingsOneSide(lg, b, a, /*checkRightSide=*/false, posInLayer, scratchKeysA, scratchKeysB);
                    }
                    if (l + 1 < numLayers) {
                        curC += countPairCrossingsOneSide(lg, a, b, /*checkRightSide=*/true, posInLayer, scratchKeysA, scratchKeysB);
                        swapC += countPairCrossingsOneSide(lg, b, a, /*checkRightSide=*/true, posInLayer, scratchKeysA, scratchKeysB);
                    }
                    if (swapC < curC) {
                        std::swap(layer[j], layer[j + 1]);
                        posInLayer[layer[j]] = static_cast<uint32_t>(j);
                        posInLayer[layer[j + 1]] = static_cast<uint32_t>(j + 1);
                        improved = true;
                    }
                }
                if (!improved) break;
            }
        };

        // Initial forward barycenter pass
        for (uint32_t l = 1; l < numLayers; ++l) {
            sortLayerByBarycenter(l, /*fromLeft=*/true);
        }

        uint64_t bestCrossings = countTotalCrossings(lg, posInLayer);
        std::vector<std::vector<uint32_t>> bestOrder = order;

        int stagnant = 0;
        for (int sweep = 0; sweep < kMaxCrossingSweeps && bestCrossings > 0; ++sweep) {
            if ((sweep & 1) == 0) {
                // Left -> Right
                for (uint32_t l = 1; l < numLayers; ++l) {
                    sortLayerByBarycenter(l, /*fromLeft=*/true);
                    transposeLayer(l);
                }
            } else {
                // Right -> Left
                for (uint32_t l = numLayers - 1; l-- > 0;) {
                    sortLayerByBarycenter(l, /*fromLeft=*/false);
                    transposeLayer(l);
                }
            }

            const uint64_t curCrossings = countTotalCrossings(lg, posInLayer);
            if (curCrossings < bestCrossings) {
                bestCrossings = curCrossings;
                bestOrder = order;
                stagnant = 0;
            } else {
                ++stagnant;
                if (stagnant >= kMaxStagnantSweeps) {
                    break;
                }
            }
        }

        return {bestCrossings, std::move(bestOrder)};
    };

    auto [bestCrossings, bestOrder] = runSeed(/*useBfsSeed=*/false);
    if (bestCrossings > 0 && numVerts <= kTwoSeedVertexLimit) {
        auto [bfsCrossings, bfsOrder] = runSeed(/*useBfsSeed=*/true);
        if (bfsCrossings < bestCrossings) {
            bestCrossings = bfsCrossings;
            bestOrder = std::move(bfsOrder);
        }
    }

    lg.layers = std::move(bestOrder);
    comp.final_crossings = static_cast<size_t>(bestCrossings);
}

// ============================================================================
// Stage 4: Pin-Aligned Variable-Height Brandes-Kopf + Left-Edge Channels
// ============================================================================

struct ChannelTrackPlan {
    float x_start = 0.0f;           // Right edge of layer i (X_i + W_i)
    float gap = 0.0f;               // Total channel width
    float margin_left = 0.0f;
    float margin_right = 0.0f;
    uint32_t track_count = 0;
    std::unordered_map<uint32_t, uint32_t> seg_wire_track; // packed (segIdx << 16 | wireSubIdx) -> track
};

float computeVertexSep(
    const LVertex& upper,
    const LVertex& lower,
    const AutoLayoutOptions& options) {
    float gap = options.node_gap_y;
    if (upper.is_dummy && lower.is_dummy) {
        gap = options.dummy_gap_y;
    } else if (upper.is_dummy || lower.is_dummy) {
        gap = options.node_to_dummy_gap_y;
    }
    return upper.height + gap;
}

// Runs one directional Brandes-Kopf pass (sweepRight: UL if true, UR if false).
// When mirrorVertical == true, runs the exact mirrored problem (DL / DR) and transforms Y back.
std::vector<float> runBrandesKopfOneDirection(
    const LayeredGraph& lg,
    const std::vector<uint8_t>& type1Conflict,
    const AutoLayoutOptions& options,
    bool sweepLeftToRight,
    bool mirrorVertical) {
    const size_t n = lg.verts.size();
    const uint32_t numLayers = static_cast<uint32_t>(lg.layers.size());

    // Build possibly-mirrored layer ordering and position lookup
    std::vector<std::vector<uint32_t>> layers = lg.layers;
    if (mirrorVertical) {
        for (auto& layer : layers) {
            std::reverse(layer.begin(), layer.end());
        }
    }
    std::vector<uint32_t> posInLayer(n, 0);
    for (uint32_t l = 0; l < numLayers; ++l) {
        for (uint32_t p = 0; p < layers[l].size(); ++p) {
            posInLayer[layers[l][p]] = p;
        }
    }

    auto pinY = [&](uint32_t vid, float origPinY) -> float {
        return mirrorVertical ? (lg.verts[vid].height - origPinY) : origPinY;
    };

    // 1. Vertical alignment with pin-to-pin block offsets
    std::vector<uint32_t> root(n);
    std::vector<uint32_t> align(n);
    std::vector<float> blockOffset(n, 0.0f);
    std::iota(root.begin(), root.end(), 0);
    std::iota(align.begin(), align.end(), 0);

    auto processLayer = [&](uint32_t l) {
        int r = -1; // Last aligned neighbor position in reference layer
        for (uint32_t v : layers[l]) {
            const auto& segs = sweepLeftToRight ? lg.inSegs[v] : lg.outSegs[v];
            if (segs.empty()) continue;

            // Collect neighbor candidates sorted by position in reference layer
            struct Cand {
                uint32_t neigh = 0;
                uint32_t segId = 0;
                uint32_t neighPos = 0;
                bool isInner = false;
                double flow = 0.0;
            };
            std::vector<Cand> cands;
            cands.reserve(segs.size());
            for (uint32_t si : segs) {
                const LSegment& s = lg.segs[si];
                const uint32_t u = sweepLeftToRight ? s.u : s.v;
                cands.push_back(Cand{u, si, posInLayer[u], s.is_inner, s.max_flow});
            }
            std::sort(cands.begin(), cands.end(), [](const Cand& a, const Cand& b) {
                if (a.neighPos != b.neighPos) return a.neighPos < b.neighPos;
                return a.segId < b.segId;
            });

            // Prefer inner segment if present, else Brandes-Kopf median(s)
            std::vector<size_t> tryOrder;
            for (size_t k = 0; k < cands.size(); ++k) {
                if (cands[k].isInner) {
                    tryOrder.push_back(k);
                }
            }
            if (tryOrder.empty()) {
                const size_t d = cands.size();
                const size_t m1 = (d - 1) / 2;
                const size_t m2 = d / 2;
                if (m1 == m2) {
                    tryOrder.push_back(m1);
                } else {
                    // For even degree: try upper median first, then lower (or higher-flow first when equal)
                    if (cands[m2].flow > cands[m1].flow + 1e-9) {
                        tryOrder.push_back(m2);
                        tryOrder.push_back(m1);
                    } else {
                        tryOrder.push_back(m1);
                        tryOrder.push_back(m2);
                    }
                }
            }

            for (size_t idx : tryOrder) {
                const Cand& c = cands[idx];
                if (align[v] != v) break;
                if (type1Conflict[c.segId]) continue;
                if (static_cast<int>(c.neighPos) <= r) continue;

                const LSegment& s = lg.segs[c.segId];
                const float uPinY = pinY(c.neigh, sweepLeftToRight ? s.rep_u_pin_y : s.rep_v_pin_y);
                const float vPinY = pinY(v, sweepLeftToRight ? s.rep_v_pin_y : s.rep_u_pin_y);

                align[c.neigh] = v;
                root[v] = root[c.neigh];
                align[v] = root[v];
                blockOffset[v] = blockOffset[c.neigh] + uPinY - vPinY;
                r = static_cast<int>(c.neighPos);
                break;
            }
        }
    };

    if (sweepLeftToRight) {
        for (uint32_t l = 1; l < numLayers; ++l) {
            processLayer(l);
        }
    } else {
        for (uint32_t l = numLayers - 1; l-- > 0;) {
            processLayer(l);
        }
    }

    // 2. Variable-height horizontal (vertical in LR layout) block compaction
    std::vector<uint32_t> sink(n);
    std::iota(sink.begin(), sink.end(), 0);
    std::vector<float> shift(n, std::numeric_limits<float>::infinity());
    std::vector<float> yRoot(n, std::numeric_limits<float>::quiet_NaN());
    std::vector<uint8_t> blockState(n, 0); // 0=unvisited, 1=visiting, 2=done

    auto placeBlock = [&](auto&& self, uint32_t b) -> void {
        if (blockState[b] != 0) return;
        blockState[b] = 1;
        yRoot[b] = 0.0f;

        uint32_t w = b;
        do {
            const uint32_t l = lg.verts[w].layer;
            const uint32_t p = posInLayer[w];
            if (p > 0) {
                const uint32_t pred = layers[l][p - 1];
                const uint32_t u = root[pred];
                if (blockState[u] == 0) {
                    self(self, u);
                }
                if (blockState[u] == 2) {
                    if (sink[b] == b) {
                        sink[b] = sink[u];
                    }
                    const float sep = computeVertexSep(lg.verts[pred], lg.verts[w], options);
                    const float requiredRootY = yRoot[u] + blockOffset[pred] + sep - blockOffset[w];
                    if (sink[b] != sink[u]) {
                        shift[sink[u]] = std::min(shift[sink[u]], yRoot[b] - requiredRootY);
                    } else {
                        yRoot[b] = std::max(yRoot[b], requiredRootY);
                    }
                }
            }
            w = align[w];
        } while (w != b);

        blockState[b] = 2;
    };

    for (uint32_t v = 0; v < n; ++v) {
        if (root[v] == v) {
            placeBlock(placeBlock, v);
        }
    }

    std::vector<float> y(n, 0.0f);
    for (uint32_t v = 0; v < n; ++v) {
        const uint32_t r = root[v];
        float val = yRoot[r] + blockOffset[v];
        if (std::isfinite(shift[sink[r]])) {
            val += shift[sink[r]];
        }
        y[v] = val;
    }

    // Safety clamp in this direction's top-down order so every layer strictly respects sep
    for (uint32_t l = 0; l < numLayers; ++l) {
        for (size_t p = 1; p < layers[l].size(); ++p) {
            const uint32_t prev = layers[l][p - 1];
            const uint32_t cur = layers[l][p];
            const float sep = computeVertexSep(lg.verts[prev], lg.verts[cur], options);
            if (y[cur] < y[prev] + sep) {
                y[cur] = y[prev] + sep;
            }
        }
    }

    if (mirrorVertical) {
        for (uint32_t v = 0; v < n; ++v) {
            y[v] = -(y[v] + lg.verts[v].height);
        }
    }

    return y;
}

void runCoordinateAssignment(
    const std::vector<LayoutNode>& allNodes,
    const AutoLayoutOptions& options,
    CompContext& comp,
    const LayeredGraph& lg,
    std::vector<float>& outVertY,
    std::vector<float>& outLayerX,
    std::vector<float>& outLayerW,
    std::vector<ChannelTrackPlan>& outChannels) {
    const size_t nv = lg.verts.size();
    const uint32_t numLayers = static_cast<uint32_t>(lg.layers.size());

    // 1. Mark Type-1 conflicts (non-inner segments crossing inner dummy-dummy segments)
    std::vector<uint8_t> type1Conflict(lg.segs.size(), 0);
    std::vector<uint32_t> posInLayer(nv, 0);
    for (uint32_t l = 0; l < numLayers; ++l) {
        for (uint32_t p = 0; p < lg.layers[l].size(); ++p) {
            posInLayer[lg.layers[l][p]] = p;
        }
    }

    for (uint32_t ch = 0; ch < lg.channelSegs.size(); ++ch) {
        const auto& segs = lg.channelSegs[ch];
        std::vector<uint32_t> innerSegs;
        for (uint32_t si : segs) {
            if (lg.segs[si].is_inner) {
                innerSegs.push_back(si);
            }
        }
        if (innerSegs.empty()) continue;

        for (uint32_t si : segs) {
            const LSegment& s = lg.segs[si];
            if (s.is_inner) continue;
            const uint32_t su = posInLayer[s.u];
            const uint32_t sv = posInLayer[s.v];
            for (uint32_t isi : innerSegs) {
                const LSegment& is = lg.segs[isi];
                const uint32_t iu = posInLayer[is.u];
                const uint32_t iv = posInLayer[is.v];
                if ((su < iu && sv > iv) || (su > iu && sv < iv)) {
                    type1Conflict[si] = 1;
                    break;
                }
            }
        }
    }

    // 2. Compute 4 directional Brandes-Kopf layouts (UL, UR, DL, DR)
    std::array<std::vector<float>, 4> ys = {
        runBrandesKopfOneDirection(lg, type1Conflict, options, /*sweepLeftToRight=*/true,  /*mirrorVertical=*/false), // UL
        runBrandesKopfOneDirection(lg, type1Conflict, options, /*sweepLeftToRight=*/false, /*mirrorVertical=*/false), // UR
        runBrandesKopfOneDirection(lg, type1Conflict, options, /*sweepLeftToRight=*/true,  /*mirrorVertical=*/true),  // DL
        runBrandesKopfOneDirection(lg, type1Conflict, options, /*sweepLeftToRight=*/false, /*mirrorVertical=*/true)   // DR
    };

    // Align all 4 layouts to the smallest total vertical span
    std::array<float, 4> minY{}, maxY{};
    size_t bestSpanIdx = 0;
    float bestSpan = std::numeric_limits<float>::infinity();
    for (size_t k = 0; k < 4; ++k) {
        float mn = std::numeric_limits<float>::infinity();
        float mx = -std::numeric_limits<float>::infinity();
        for (size_t v = 0; v < nv; ++v) {
            mn = std::min(mn, ys[k][v]);
            mx = std::max(mx, ys[k][v] + lg.verts[v].height);
        }
        minY[k] = std::isfinite(mn) ? mn : 0.0f;
        maxY[k] = std::isfinite(mx) ? mx : 0.0f;
        const float span = maxY[k] - minY[k];
        if (span < bestSpan) {
            bestSpan = span;
            bestSpanIdx = k;
        }
    }

    for (size_t k = 0; k < 4; ++k) {
        const bool alignTop = (k == 0 || k == 1);
        const float delta = alignTop ? (minY[bestSpanIdx] - minY[k]) : (maxY[bestSpanIdx] - maxY[k]);
        for (size_t v = 0; v < nv; ++v) {
            ys[k][v] += delta;
        }
    }

    // Balanced median of the 4 coordinates
    outVertY.resize(nv, 0.0f);
    for (size_t v = 0; v < nv; ++v) {
        std::array<float, 4> vals = {ys[0][v], ys[1][v], ys[2][v], ys[3][v]};
        std::sort(vals.begin(), vals.end());
        outVertY[v] = 0.5f * (vals[1] + vals[2]);
    }

    // Hard non-overlap forward repair pass per layer
    for (uint32_t l = 0; l < numLayers; ++l) {
        for (size_t p = 1; p < lg.layers[l].size(); ++p) {
            const uint32_t prev = lg.layers[l][p - 1];
            const uint32_t cur = lg.layers[l][p];
            const float sep = computeVertexSep(lg.verts[prev], lg.verts[cur], options);
            if (outVertY[cur] < outVertY[prev] + sep) {
                outVertY[cur] = outVertY[prev] + sep;
            }
        }
    }

    // Normalize component vertical origin to 0
    float compMinY = std::numeric_limits<float>::infinity();
    for (size_t v = 0; v < nv; ++v) {
        compMinY = std::min(compMinY, outVertY[v]);
    }
    if (std::isfinite(compMinY)) {
        for (size_t v = 0; v < nv; ++v) {
            outVertY[v] -= compMinY;
        }
    }

    // 3. Horizontal X coordinates: column widths, column heights, label gutters, and Left-Edge channel track coloring
    outLayerW.assign(numLayers, 0.0f);
    std::vector<float> colHeight(numLayers, 0.0f);
    std::vector<float> gutterLeft(numLayers, 0.0f);
    std::vector<float> gutterRight(numLayers, 0.0f);

    for (uint32_t l = 0; l < numLayers; ++l) {
        float colMinY = std::numeric_limits<float>::infinity();
        float colMaxY = -std::numeric_limits<float>::infinity();
        for (uint32_t v : lg.layers[l]) {
            if (lg.verts[v].is_dummy) continue;
            const LayoutNode& ln = allNodes[comp.global_nodes[lg.verts[v].comp_node_idx]];
            outLayerW[l] = std::max(outLayerW[l], ln.size.x);
            colMinY = std::min(colMinY, outVertY[v]);
            colMaxY = std::max(colMaxY, outVertY[v] + ln.size.y);
            if (ln.has_left_outside_label) {
                gutterLeft[l] = NodeLayoutMetrics::kOutsideLabelGutter;
            }
            if (ln.has_right_outside_label) {
                gutterRight[l] = NodeLayoutMetrics::kOutsideLabelGutter;
            }
        }
        if (std::isfinite(colMinY) && colMaxY > colMinY) {
            colHeight[l] = colMaxY - colMinY;
        }
    }

    outChannels.assign(numLayers > 0 ? numLayers - 1 : 0, ChannelTrackPlan{});
    for (uint32_t ch = 0; ch < outChannels.size(); ++ch) {
        struct Interval {
            float yMin = 0.0f;
            float yMax = 0.0f;
            uint32_t key = 0;
        };
        std::vector<Interval> intervals;
        float maxWireDeltaY = 0.0f;
        for (uint32_t si : lg.channelSegs[ch]) {
            const LSegment& s = lg.segs[si];
            if (s.is_reversed) continue; // Back-edges use dedicated return lanes
            if (s.is_inner) {
                const float ya = outVertY[s.u] + lg.verts[s.u].height * 0.5f;
                const float yb = outVertY[s.v] + lg.verts[s.v].height * 0.5f;
                const float dy = std::abs(ya - yb);
                maxWireDeltaY = std::max(maxWireDeltaY, dy);
                if (dy > kPinAlignEps) {
                    intervals.push_back(Interval{std::min(ya, yb), std::max(ya, yb), (si << 16)});
                }
            } else {
                for (uint32_t wk = 0; wk < s.wires.size(); ++wk) {
                    const float ya = outVertY[s.u] + s.wires[wk].dag_src_pin_y;
                    const float yb = outVertY[s.v] + s.wires[wk].dag_dst_pin_y;
                    const float dy = std::abs(ya - yb);
                    maxWireDeltaY = std::max(maxWireDeltaY, dy);
                    if (dy > kPinAlignEps) {
                        intervals.push_back(Interval{std::min(ya, yb), std::max(ya, yb), (si << 16) | wk});
                    }
                }
            }
        }

        // Left-Edge interval coloring
        std::sort(intervals.begin(), intervals.end(), [](const Interval& a, const Interval& b) {
            const int64_t qMinA = quantizeKey(a.yMin);
            const int64_t qMinB = quantizeKey(b.yMin);
            if (qMinA != qMinB) return qMinA < qMinB;
            const int64_t qMaxA = quantizeKey(a.yMax);
            const int64_t qMaxB = quantizeKey(b.yMax);
            if (qMaxA != qMaxB) return qMaxA < qMaxB;
            return a.key < b.key;
        });

        std::vector<float> trackEndY;
        ChannelTrackPlan& plan = outChannels[ch];
        for (const auto& iv : intervals) {
            uint32_t assigned = static_cast<uint32_t>(trackEndY.size());
            for (uint32_t t = 0; t < trackEndY.size(); ++t) {
                if (trackEndY[t] + 6.0f <= iv.yMin) {
                    assigned = t;
                    break;
                }
            }
            if (assigned == trackEndY.size()) {
                trackEndY.push_back(iv.yMax);
            } else {
                trackEndY[assigned] = iv.yMax;
            }
            plan.seg_wire_track[iv.key] = assigned;
        }
        plan.track_count = static_cast<uint32_t>(trackEndY.size());

        // Adaptive horizontal spacing: tall columns and steep vertical wire drops open up
        // automatically so curves stay smooth and vertical bundles remain readable.
        const float gutterGap = gutterRight[ch] + gutterLeft[ch + 1] + 24.0f;
        const float adjColH = std::max(colHeight[ch], colHeight[ch + 1]);
        const float slopeExtraX = std::min(160.0f, maxWireDeltaY * 0.24f);
        const float heightExtraX = (adjColH > 260.0f) ? std::min(110.0f, (adjColH - 260.0f) * 0.14f) : 0.0f;
        const float trackExtraX = static_cast<float>(plan.track_count) * options.track_spacing_x;
        const float extraX = std::min(options.max_channel_extra_x,
                                      trackExtraX + std::max(slopeExtraX, heightExtraX));
        plan.gap = std::max(options.base_layer_gap, gutterGap) + extraX;
        plan.margin_left = std::max(wire_geom::kRightAnglePinStub + 6.0f, gutterRight[ch] * 0.5f);
        plan.margin_right = std::max(wire_geom::kRightAnglePinStub + 6.0f, gutterLeft[ch + 1] * 0.5f);
    }

    outLayerX.assign(numLayers, 0.0f);
    for (uint32_t l = 0; l + 1 < numLayers; ++l) {
        outChannels[l].x_start = outLayerX[l] + outLayerW[l];
        outLayerX[l + 1] = outLayerX[l] + outLayerW[l] + outChannels[l].gap;
    }

    // Center each real node horizontally within its layer column
    const uint32_t realCount = static_cast<uint32_t>(comp.global_nodes.size());
    comp.node_pos.resize(realCount);
    for (uint32_t i = 0; i < realCount; ++i) {
        const uint32_t l = comp.node_layer[i];
        const float x = outLayerX[l] + (outLayerW[l] - lg.verts[i].width) * 0.5f;
        comp.node_pos[i] = Vec2{x, outVertY[i]};
    }
}

// ============================================================================
// Stage 5: Style-Agnostic Clean Link Waypoints & Obstacle Safety Verification
// ============================================================================

float computeChannelTrackX(const ChannelTrackPlan& plan, uint32_t trackIdx) {
    const float usable = std::max(2.0f, plan.gap - plan.margin_left - plan.margin_right);
    const float denom = static_cast<float>(plan.track_count + 1);
    return plan.x_start + plan.margin_left +
           (static_cast<float>(trackIdx + 1) / denom) * usable;
}

bool wirePathClipsAnyNode(
    Vec2 start,
    Vec2 end,
    const std::vector<Vec2>& waypoints,
    LinkStyle style,
    const std::vector<Rect>& nodeRects,
    uint32_t skipNodeA,
    uint32_t skipNodeB) {
    const WirePath path = wire_geom::computeWirePath(
        start, end, Vec2{1.0f, 0.0f}, Vec2{-1.0f, 0.0f}, waypoints, style);
    if (path.polyline.size() < 2) return false;

    for (size_t r = 0; r < nodeRects.size(); ++r) {
        if (r == skipNodeA || r == skipNodeB) continue;
        const Rect& box = nodeRects[r];
        if (!wire_geom::rectsOverlap(path.bounds, box)) continue;
        for (size_t i = 0; i + 1 < path.polyline.size(); ++i) {
            if (wire_geom::segmentIntersectsRect(path.polyline[i], path.polyline[i + 1], box)) {
                return true;
            }
        }
    }
    return false;
}

void generateComponentWaypoints(
    const std::vector<LayoutNode>& allNodes,
    const std::vector<LayoutEdge>& allEdges,
    const AutoLayoutOptions& options,
    const LayeredGraph& lg,
    const std::vector<float>& vertY,
    const std::vector<float>& layerX,
    const std::vector<float>& layerW,
    const std::vector<ChannelTrackPlan>& channels,
    CompContext& comp) {
    const uint32_t realCount = static_cast<uint32_t>(comp.global_nodes.size());
    const uint32_t numLayers = static_cast<uint32_t>(lg.layers.size());

    // Real node bounding boxes (padded by 3px for clean visual clearance)
    std::vector<Rect> paddedNodeRects(realCount);
    std::vector<float> layerMinLeft(numLayers, std::numeric_limits<float>::infinity());
    std::vector<float> layerMaxRight(numLayers, -std::numeric_limits<float>::infinity());
    std::vector<float> layerMinTop(numLayers, std::numeric_limits<float>::infinity());
    std::vector<float> layerMaxBottom(numLayers, -std::numeric_limits<float>::infinity());

    for (uint32_t i = 0; i < realCount; ++i) {
        const LayoutNode& ln = allNodes[comp.global_nodes[i]];
        paddedNodeRects[i] = makeNodeRect(comp.node_pos[i], ln.size, 3.0f);
        const uint32_t l = comp.node_layer[i];
        layerMinLeft[l] = std::min(layerMinLeft[l], comp.node_pos[i].x);
        layerMaxRight[l] = std::max(layerMaxRight[l], comp.node_pos[i].x + ln.size.x);
        layerMinTop[l] = std::min(layerMinTop[l], comp.node_pos[i].y);
        layerMaxBottom[l] = std::max(layerMaxBottom[l], comp.node_pos[i].y + ln.size.y);
    }

    auto clampToOpenChannel = [&](uint32_t ch, float x) -> float {
        const float leftBound = std::isfinite(layerMaxRight[ch])
            ? (layerMaxRight[ch] + kChannelEdgePaddingX)
            : (layerX[ch] + layerW[ch] + kChannelEdgePaddingX);
        const float rightBound = std::isfinite(layerMinLeft[ch + 1])
            ? (layerMinLeft[ch + 1] - kChannelEdgePaddingX)
            : (layerX[ch + 1] - kChannelEdgePaddingX);
        if (leftBound <= rightBound) {
            return std::clamp(x, leftBound, rightBound);
        }
        return 0.5f * (leftBound + rightBound);
    };

    // Map (di_edge_idx, step_channel) -> segment ID for track lookups
    std::unordered_map<uint64_t, uint32_t> diChannelToSeg;
    diChannelToSeg.reserve(lg.segs.size());
    for (uint32_t si = 0; si < lg.segs.size(); ++si) {
        const LSegment& s = lg.segs[si];
        const uint32_t ch = lg.verts[s.u].layer;
        diChannelToSeg[(static_cast<uint64_t>(s.di_edge_idx) << 32) | ch] = si;
    }

    auto lookupTrackX = [&](uint32_t diEdgeIdx, uint32_t ch, uint32_t wireSubIdx) -> float {
        const auto segIt = diChannelToSeg.find((static_cast<uint64_t>(diEdgeIdx) << 32) | ch);
        if (segIt != diChannelToSeg.end() && ch < channels.size()) {
            const uint32_t si = segIt->second;
            const uint32_t key = (si << 16) | wireSubIdx;
            const auto trIt = channels[ch].seg_wire_track.find(key);
            if (trIt != channels[ch].seg_wire_track.end()) {
                return clampToOpenChannel(ch, computeChannelTrackX(channels[ch], trIt->second));
            }
        }
        if (ch < channels.size()) {
            return clampToOpenChannel(ch, channels[ch].x_start + channels[ch].gap * 0.5f);
        }
        return 0.0f;
    };

    // Track allocated horizontal feedback lanes by (y, xMin, xMax) so parallel overlapping loops
    // stay cleanly separated without blocking unrelated columns.
    struct UsedHorizontalLane {
        float y = 0.0f;
        float xMin = 0.0f;
        float xMax = 0.0f;
    };
    uint32_t overheadLoopCount = 0;
    uint32_t underneathLoopCount = 0;
    std::vector<UsedHorizontalLane> usedHorizontalLanes;

    auto routeClearOverheadOrUnderneath = [&](uint32_t uIdx, uint32_t vIdx,
                                              Vec2 fromPos, Vec2 toPos,
                                              uint32_t minL, uint32_t maxL,
                                              float xOut, float xIn) -> std::vector<Vec2> {
        float spanMinTop = std::numeric_limits<float>::infinity();
        float spanMaxBottom = -std::numeric_limits<float>::infinity();
        std::vector<std::pair<float, float>> blockedBands;

        for (uint32_t i = 0; i < realCount; ++i) {
            const uint32_t l = comp.node_layer[i];
            if (l < minL || l > maxL) continue;
            const float top = comp.node_pos[i].y;
            const float bot = top + allNodes[comp.global_nodes[i]].size.y;
            spanMinTop = std::min(spanMinTop, top);
            spanMaxBottom = std::max(spanMaxBottom, bot);
            blockedBands.emplace_back(top - 16.0f, bot + 16.0f);
        }
        if (!std::isfinite(spanMinTop)) {
            spanMinTop = std::min(fromPos.y, toPos.y);
            spanMaxBottom = std::max(fromPos.y, toPos.y);
        }

        const float midPinY = 0.5f * (fromPos.y + toPos.y);
        const float laneXMin = std::min(xOut, xIn);
        const float laneXMax = std::max(xOut, xIn);
        const Rect uBox = makeNodeRect(comp.node_pos[uIdx], allNodes[comp.global_nodes[uIdx]].size, 3.0f);
        const Rect vBox = makeNodeRect(comp.node_pos[vIdx], allNodes[comp.global_nodes[vIdx]].size, 3.0f);

        auto trialIsClear = [&](const std::vector<Vec2>& trial) -> bool {
            if (wire_geom::segmentIntersectsRect(trial[0], trial[1], uBox) ||
                wire_geom::segmentIntersectsRect(trial[0], trial[1], vBox)) {
                return false;
            }
            return !wirePathClipsAnyNode(fromPos, toPos, trial, LinkStyle::Bezier, paddedNodeRects, uIdx, vIdx) &&
                   !wirePathClipsAnyNode(fromPos, toPos, trial, LinkStyle::Straight, paddedNodeRects, uIdx, vIdx) &&
                   !wirePathClipsAnyNode(fromPos, toPos, trial, LinkStyle::RightAngle, paddedNodeRects, uIdx, vIdx);
        };

        auto overlapsUsedLane = [&](float candY) -> bool {
            for (const UsedHorizontalLane& u : usedHorizontalLanes) {
                if (laneXMax >= u.xMin - 8.0f && laneXMin <= u.xMax + 8.0f &&
                    std::abs(u.y - candY) < kLoopLaneStrideY - 1.0f) {
                    return true;
                }
            }
            return false;
        };

        // 1. Collect candidate horizontal lanes from:
        //    (a) open interior gaps between node rows across [minL .. maxL], sampling near the
        //        gap edges (gapTop / gapBot) as well as gapMid so wide vertical gaps hug the
        //        adjacent nodes instead of arching hundreds of pixels into empty space, AND
        //    (b) close overhead / underneath lanes outside [spanMinTop .. spanMaxBottom],
        //    so whichever clear lane is actually closest to midPinY wins.
        std::vector<float> candidates;
        auto pushCandidate = [&](float candY) {
            if (!std::isfinite(candY)) return;
            if (std::abs(candY - fromPos.y) < kLoopClearanceY ||
                std::abs(candY - toPos.y) < kLoopClearanceY) {
                return;
            }
            if (overlapsUsedLane(candY)) return;
            candidates.push_back(candY);
        };

        if (!blockedBands.empty()) {
            std::sort(blockedBands.begin(), blockedBands.end());
            std::vector<std::pair<float, float>> merged;
            for (const auto& b : blockedBands) {
                if (merged.empty() || b.first > merged.back().second) {
                    merged.push_back(b);
                } else {
                    merged.back().second = std::max(merged.back().second, b.second);
                }
            }
            for (size_t g = 0; g + 1 < merged.size(); ++g) {
                const float gapTop = merged[g].second;
                const float gapBot = merged[g + 1].first;
                if (gapBot < gapTop) continue;
                const float gapMid = 0.5f * (gapTop + gapBot);
                const float nearestY = std::clamp(midPinY, gapTop, gapBot);
                for (int k = 0; k <= 5; ++k) {
                    const float step = static_cast<float>(k) * kLoopLaneStrideY;
                    if (gapTop + step <= gapBot) pushCandidate(gapTop + step);
                    if (gapBot - step >= gapTop) pushCandidate(gapBot - step);
                }
                for (int k = -2; k <= 2; ++k) {
                    const float off = static_cast<float>(k) * kLoopLaneStrideY;
                    if (nearestY + off >= gapTop && nearestY + off <= gapBot) {
                        pushCandidate(nearestY + off);
                    }
                    if (gapMid + off >= gapTop && gapMid + off <= gapBot) {
                        pushCandidate(gapMid + off);
                    }
                }
            }
        }

        const float baseAbove = std::min({spanMinTop - kLoopClearanceY,
                                          fromPos.y - kLoopClearanceY,
                                          toPos.y - kLoopClearanceY});
        const float baseBelow = std::max({spanMaxBottom + kLoopClearanceY,
                                          fromPos.y + kLoopClearanceY,
                                          toPos.y + kLoopClearanceY});
        for (int k = 0; k <= 6; ++k) {
            const float step = static_cast<float>(k) * kLoopLaneStrideY;
            pushCandidate(baseAbove - step);
            pushCandidate(baseBelow + step);
        }

        // Sort candidates deterministically by proximity to midPinY
        std::sort(candidates.begin(), candidates.end(), [&](float a, float b) {
            const int64_t da = quantizeKey(std::abs(a - midPinY));
            const int64_t db = quantizeKey(std::abs(b - midPinY));
            if (da != db) return da < db;
            return a < b;
        });
        for (float candY : candidates) {
            std::vector<Vec2> trial = {Vec2{xOut, candY}, Vec2{xIn, candY}};
            if (trialIsClear(trial)) {
                usedHorizontalLanes.push_back(UsedHorizontalLane{candY, laneXMin, laneXMax});
                return trial;
            }
        }

        // 2. Overflow fallback when >6 stacked loops saturate the local corridor
        const float candAbove = baseAbove - static_cast<float>(overheadLoopCount) * kLoopLaneStrideY;
        const float candBelow = baseBelow + static_cast<float>(underneathLoopCount) * kLoopLaneStrideY;
        const bool preferAbove = (std::abs(candAbove - midPinY) <= std::abs(candBelow - midPinY));

        float laneY = preferAbove ? candAbove : candBelow;
        if (preferAbove) {
            ++overheadLoopCount;
        } else {
            ++underneathLoopCount;
        }

        std::vector<Vec2> wps = {Vec2{xOut, laneY}, Vec2{xIn, laneY}};
        // Verify against all 3 styles; if a tall intermediate node still gets clipped by Bezier,
        // expand outward in 16px increments until clear.
        for (int attempt = 0; attempt < 8; ++attempt) {
            if (trialIsClear(wps)) break;
            laneY += preferAbove ? -16.0f : 16.0f;
            wps[0].y = laneY;
            wps[1].y = laneY;
        }
        usedHorizontalLanes.push_back(UsedHorizontalLane{laneY, laneXMin, laneXMax});
        return wps;
    };

    // 1. Route all DiEdge wires
    for (uint32_t ei = 0; ei < comp.di_edges.size(); ++ei) {
        const DiEdge& e = comp.di_edges[ei];
        const uint32_t uIdx = e.orig_u;
        const uint32_t vIdx = e.orig_v;
        const LayoutNode& uNode = allNodes[comp.global_nodes[uIdx]];
        const uint32_t lu = comp.node_layer[uIdx];
        const uint32_t lv = comp.node_layer[vIdx];
        const size_t wireCount = e.wire_indices.size();

        for (size_t wk = 0; wk < wireCount; ++wk) {
            const uint32_t globalEdgeIdx = e.wire_indices[wk];
            const LayoutEdge& le = allEdges[globalEdgeIdx];
            const Vec2 fromPos{comp.node_pos[uIdx].x + uNode.size.x, comp.node_pos[uIdx].y + le.from_pin_local_y};
            const Vec2 toPos{comp.node_pos[vIdx].x, comp.node_pos[vIdx].y + le.to_pin_local_y};

            std::vector<Vec2> wps;

            if (e.is_reversed) {
                // Feedback / back-edge (lv <= lu)
                const float xOutBase = std::max(fromPos.x + kLoopClearanceX,
                                                (std::isfinite(layerMaxRight[lu]) ? layerMaxRight[lu] : fromPos.x) + kLoopClearanceX);
                const float xInBase = std::min(toPos.x - kLoopClearanceX,
                                               (std::isfinite(layerMinLeft[lv]) ? layerMinLeft[lv] : toPos.x) - kLoopClearanceX);
                const float xOut = xOutBase + static_cast<float>(wk) * kLoopLaneStrideX;
                const float xIn = xInBase - static_cast<float>(wk) * kLoopLaneStrideX;

                // Try dummy corridor first if this back-edge spanned >= 2 layers and clears pins & nodes
                bool usedCorridor = false;
                const auto& dummies = lg.diEdgeDummies[ei];
                if (!dummies.empty()) {
                    const float baseLaneY = vertY[dummies.front()] + lg.verts[dummies.front()].height * 0.5f;
                    bool flat = true;
                    for (uint32_t d : dummies) {
                        const float dy = vertY[d] + lg.verts[d].height * 0.5f;
                        if (std::abs(dy - baseLaneY) > kPinAlignEps) {
                            flat = false;
                            break;
                        }
                    }
                    const float staggerY = (static_cast<float>(wk) - 0.5f * static_cast<float>(wireCount - 1)) * kParallelWireOffset;
                    const float candY = baseLaneY + staggerY;
                    if (flat &&
                        std::abs(candY - fromPos.y) >= kLoopClearanceY &&
                        std::abs(candY - toPos.y) >= kLoopClearanceY) {
                        std::vector<Vec2> trial = {Vec2{xOut, candY}, Vec2{xIn, candY}};
                        const bool clips =
                            wirePathClipsAnyNode(fromPos, toPos, trial, LinkStyle::Bezier, paddedNodeRects, uIdx, vIdx) ||
                            wirePathClipsAnyNode(fromPos, toPos, trial, LinkStyle::Straight, paddedNodeRects, uIdx, vIdx) ||
                            wirePathClipsAnyNode(fromPos, toPos, trial, LinkStyle::RightAngle, paddedNodeRects, uIdx, vIdx);
                        // Also make sure the horizontal return track does not cross u or v body
                        const Rect uBox = makeNodeRect(comp.node_pos[uIdx], uNode.size, 3.0f);
                        const Rect vBox = makeNodeRect(comp.node_pos[vIdx], allNodes[comp.global_nodes[vIdx]].size, 3.0f);
                        const bool clipsEndpoints =
                            wire_geom::segmentIntersectsRect(trial[0], trial[1], uBox) ||
                            wire_geom::segmentIntersectsRect(trial[0], trial[1], vBox);
                        if (!clips && !clipsEndpoints) {
                            wps = std::move(trial);
                            usedHorizontalLanes.push_back(
                                UsedHorizontalLane{candY, std::min(xOut, xIn), std::max(xOut, xIn)});
                            usedCorridor = true;
                        }
                    }
                }
                if (!usedCorridor) {
                    const uint32_t minL = std::min(lu, lv);
                    const uint32_t maxL = std::max(lu, lv);
                    wps = routeClearOverheadOrUnderneath(uIdx, vIdx, fromPos, toPos, minL, maxL, xOut, xIn);
                }
            } else if (lv == lu + 1) {
                // Adjacent forward edge
                if (std::abs(fromPos.y - toPos.y) <= kPinAlignEps) {
                    // Dead-straight horizontal wire: 0 waypoints
                } else if (options.link_style == LinkStyle::RightAngle &&
                           lu < channels.size() && channels[lu].track_count >= 2) {
                    const float xTrack = lookupTrackX(ei, lu, static_cast<uint32_t>(wk));
                    wps.push_back(Vec2{xTrack, 0.5f * (fromPos.y + toPos.y)});
                }
            } else if (lv > lu + 1) {
                // Long-span forward edge:
                // In Bezier mode, emit 0 waypoints whenever a direct curve clears all non-endpoint nodes,
                // avoiding redundant S-wiggles across open space while preserving clean corridor routing
                // for Straight/RightAngle and obstructed Bezier curves.
                const bool bezierDirectClear =
                    (options.link_style == LinkStyle::Bezier) &&
                    !wirePathClipsAnyNode(fromPos, toPos, {}, LinkStyle::Bezier, paddedNodeRects, uIdx, vIdx);

                if (!bezierDirectClear) {
                    const auto& dummies = lg.diEdgeDummies[ei];
                    const float staggerY = (static_cast<float>(wk) - 0.5f * static_cast<float>(wireCount - 1)) * kParallelWireOffset;

                    struct CorridorRun {
                        uint32_t startLayer = 0;
                        uint32_t endLayer = 0;
                        float y = 0.0f;
                    };
                    std::vector<CorridorRun> runs;
                    for (uint32_t d : dummies) {
                        const float dy = vertY[d] + lg.verts[d].height * 0.5f + staggerY;
                        const uint32_t dl = lg.verts[d].layer;
                        if (!runs.empty() && std::abs(runs.back().y - dy) <= kPinAlignEps) {
                            runs.back().endLayer = dl;
                        } else {
                            runs.push_back(CorridorRun{dl, dl, dy});
                        }
                    }

                    if (runs.size() == 1) {
                        const float yRun = runs[0].y;
                        if (std::abs(yRun - fromPos.y) <= kPinAlignEps &&
                            std::abs(yRun - toPos.y) <= kPinAlignEps &&
                            !wirePathClipsAnyNode(fromPos, toPos, {}, options.link_style, paddedNodeRects, uIdx, vIdx)) {
                            // Perfectly horizontal unobstructed bypass: 0 waypoints needed
                        } else {
                            const float xEnter = lookupTrackX(ei, lu, static_cast<uint32_t>(wk));
                            const float xExit = lookupTrackX(ei, lv - 1, static_cast<uint32_t>(wk));
                            if (options.link_style == LinkStyle::Bezier) {
                                // Prefer 1 smooth arch midpoint in Bezier when it clears all obstacles
                                std::vector<Vec2> singleWp = {Vec2{0.5f * (xEnter + xExit), yRun}};
                                if (!wirePathClipsAnyNode(fromPos, toPos, singleWp, LinkStyle::Bezier, paddedNodeRects, uIdx, vIdx)) {
                                    wps = std::move(singleWp);
                                } else {
                                    wps = {Vec2{xEnter, yRun}, Vec2{xExit, yRun}};
                                }
                            } else {
                                wps = {Vec2{xEnter, yRun}, Vec2{xExit, yRun}};
                            }
                        }
                    } else if (runs.size() > 1) {
                        const float xEnter = lookupTrackX(ei, lu, static_cast<uint32_t>(wk));
                        wps.push_back(Vec2{xEnter, runs.front().y});
                        for (size_t r = 0; r + 1 < runs.size(); ++r) {
                            const float xBend = lookupTrackX(ei, runs[r].endLayer, 0);
                            wps.push_back(Vec2{xBend, runs[r].y});
                            wps.push_back(Vec2{xBend, runs[r + 1].y});
                        }
                        const float xExit = lookupTrackX(ei, lv - 1, static_cast<uint32_t>(wk));
                        wps.push_back(Vec2{xExit, runs.back().y});
                    }

                    // Obstacle Safety Verification Pass
                    auto clipsActiveStyles = [&](const std::vector<Vec2>& cand) {
                        if (options.link_style == LinkStyle::Bezier) {
                            return wirePathClipsAnyNode(fromPos, toPos, cand, LinkStyle::Bezier, paddedNodeRects, uIdx, vIdx);
                        }
                        return wirePathClipsAnyNode(fromPos, toPos, cand, LinkStyle::Bezier, paddedNodeRects, uIdx, vIdx) ||
                               wirePathClipsAnyNode(fromPos, toPos, cand, LinkStyle::Straight, paddedNodeRects, uIdx, vIdx) ||
                               wirePathClipsAnyNode(fromPos, toPos, cand, LinkStyle::RightAngle, paddedNodeRects, uIdx, vIdx);
                    };

                    if (clipsActiveStyles(wps)) {
                        bool fixed = false;
                        if (wps.size() == 2 && std::abs(wps[0].y - wps[1].y) <= kPinAlignEps) {
                            const float baseY = wps[0].y;
                            for (float delta : {8.0f, -8.0f, 16.0f, -16.0f, 24.0f, -24.0f}) {
                                std::vector<Vec2> trial = {Vec2{wps[0].x, baseY + delta}, Vec2{wps[1].x, baseY + delta}};
                                if (!clipsActiveStyles(trial)) {
                                    wps = std::move(trial);
                                    fixed = true;
                                    break;
                                }
                            }
                        }
                        if (!fixed) {
                            const float xEnter = lookupTrackX(ei, lu, static_cast<uint32_t>(wk));
                            const float xExit = lookupTrackX(ei, lv - 1, static_cast<uint32_t>(wk));
                            wps = routeClearOverheadOrUnderneath(uIdx, vIdx, fromPos, toPos, lu + 1, lv - 1, xEnter, xExit);
                        }
                    }
                }
            }

            comp.wire_waypoints.emplace_back(globalEdgeIdx, std::move(wps));
        }
    }

    // 2. Route self-loops explicitly above their node (or clear of column obstacles)
    std::unordered_map<uint32_t, uint32_t> selfLoopCountByNode;
    for (uint32_t globalEdgeIdx : comp.self_loops) {
        const LayoutEdge& le = allEdges[globalEdgeIdx];
        uint32_t uIdx = 0;
        for (uint32_t i = 0; i < realCount; ++i) {
            if (comp.global_nodes[i] == le.from_node) {
                uIdx = i;
                break;
            }
        }
        const LayoutNode& uNode = allNodes[comp.global_nodes[uIdx]];
        const Vec2 pos = comp.node_pos[uIdx];
        const uint32_t lu = comp.node_layer[uIdx];
        const uint32_t k = selfLoopCountByNode[uIdx]++;

        const Vec2 fromPos{pos.x + uNode.size.x, pos.y + le.from_pin_local_y};
        const Vec2 toPos{pos.x, pos.y + le.to_pin_local_y};
        const float xOut = pos.x + uNode.size.x + kLoopClearanceX + static_cast<float>(k) * kLoopLaneStrideX;
        const float xIn = pos.x - kLoopClearanceX - static_cast<float>(k) * kLoopLaneStrideX;
        const float laneY = pos.y - kLoopClearanceY - static_cast<float>(k) * kLoopLaneStrideY;

        std::vector<Vec2> wps = {Vec2{xOut, laneY}, Vec2{xIn, laneY}};
        const bool clips =
            wirePathClipsAnyNode(fromPos, toPos, wps, LinkStyle::Bezier, paddedNodeRects, uIdx, uIdx) ||
            wirePathClipsAnyNode(fromPos, toPos, wps, LinkStyle::Straight, paddedNodeRects, uIdx, uIdx) ||
            wirePathClipsAnyNode(fromPos, toPos, wps, LinkStyle::RightAngle, paddedNodeRects, uIdx, uIdx);
        if (clips) {
            const float safeXOut = std::max(xOut, (std::isfinite(layerMaxRight[lu]) ? layerMaxRight[lu] : fromPos.x) + kLoopClearanceX + static_cast<float>(k) * kLoopLaneStrideX);
            const float safeXIn = std::min(xIn, (std::isfinite(layerMinLeft[lu]) ? layerMinLeft[lu] : toPos.x) - kLoopClearanceX - static_cast<float>(k) * kLoopLaneStrideX);
            wps = routeClearOverheadOrUnderneath(uIdx, uIdx, fromPos, toPos, lu, lu, safeXOut, safeXIn);
        }

        comp.wire_waypoints.emplace_back(globalEdgeIdx, std::move(wps));
    }
}

// ============================================================================
// Component-Level Pipeline Driver
// ============================================================================

void layoutComponent(
    const std::vector<LayoutNode>& allNodes,
    const std::vector<LayoutEdge>& allEdges,
    const AutoLayoutOptions& options,
    Vec2 selectionCenter,
    CompContext& comp) {
    const uint32_t n = static_cast<uint32_t>(comp.global_nodes.size());
    if (n == 0) return;

    if (n == 1) {
        comp.node_pos = {Vec2{0.0f, 0.0f}};
        comp.node_layer = {0};
        comp.layer_count = 1;
        comp.final_crossings = 0;
        if (!comp.self_loops.empty()) {
            const LayoutNode& uNode = allNodes[comp.global_nodes[0]];
            for (uint32_t k = 0; k < comp.self_loops.size(); ++k) {
                const float xOut = uNode.size.x + kLoopClearanceX + static_cast<float>(k) * kLoopLaneStrideX;
                const float xIn = -kLoopClearanceX - static_cast<float>(k) * kLoopLaneStrideX;
                const float laneY = -kLoopClearanceY - static_cast<float>(k) * kLoopLaneStrideY;
                comp.wire_waypoints.emplace_back(
                    comp.self_loops[k], std::vector<Vec2>{Vec2{xOut, laneY}, Vec2{xIn, laneY}});
            }
        }
        const LayoutNode& ln = allNodes[comp.global_nodes[0]];
        comp.local_bounds = makeNodeRect(Vec2{0.0f, 0.0f}, ln.size);
        return;
    }

    // Stage 1: Cycle handling
    runCycleRemoval(allNodes, comp, selectionCenter);

    // Stage 2: Layer assignment
    runLayerAssignment(allNodes, comp);

    // Build expanded layered graph with dummies
    LayeredGraph lg = buildLayeredGraph(allNodes, allEdges, comp, options);

    // Stage 3: Crossing reduction
    runCrossingReduction(allNodes, comp, lg);

    // Stage 4: Coordinates + channels
    std::vector<float> vertY;
    std::vector<float> layerX;
    std::vector<float> layerW;
    std::vector<ChannelTrackPlan> channels;
    runCoordinateAssignment(allNodes, options, comp, lg, vertY, layerX, layerW, channels);

    // Optional per-component grid snap BEFORE waypoint generation so waypoints match snapped pins
    if (options.snap_to_grid && options.grid_snap_size > 0.0f) {
        const float step = grid_snap::clampGridSnapSize(options.grid_snap_size);
        float prevLayerMaxRight = -std::numeric_limits<float>::infinity();
        for (uint32_t l = 0; l < lg.layers.size(); ++l) {
            std::vector<uint32_t> realInLayer;
            for (uint32_t vid : lg.layers[l]) {
                if (!lg.verts[vid].is_dummy) {
                    realInLayer.push_back(lg.verts[vid].comp_node_idx);
                }
            }
            float layerMaxR = prevLayerMaxRight;
            for (size_t j = 0; j < realInLayer.size(); ++j) {
                const uint32_t ci = realInLayer[j];
                float sx = snapCoord(comp.node_pos[ci].x, step);
                if (std::isfinite(prevLayerMaxRight)) {
                    const float minAllowedX = prevLayerMaxRight + options.base_layer_gap * 0.5f;
                    if (sx < minAllowedX) {
                        sx = std::ceil(minAllowedX / step) * step;
                    }
                }
                comp.node_pos[ci].x = sx;
                comp.node_pos[ci].y = snapCoord(comp.node_pos[ci].y, step);
                if (j > 0) {
                    const uint32_t prev = realInLayer[j - 1];
                    const float minAllowedY = comp.node_pos[prev].y +
                                              allNodes[comp.global_nodes[prev]].size.y +
                                              options.node_gap_y;
                    if (comp.node_pos[ci].y < minAllowedY) {
                        comp.node_pos[ci].y = std::ceil(minAllowedY / step) * step;
                    }
                }
                vertY[ci] = comp.node_pos[ci].y;
                layerMaxR = std::max(layerMaxR, comp.node_pos[ci].x + allNodes[comp.global_nodes[ci]].size.x);
            }
            if (!realInLayer.empty()) {
                prevLayerMaxRight = layerMaxR;
            }
        }
    }

    // Stage 5: Waypoints
    generateComponentWaypoints(allNodes, allEdges, options, lg, vertY, layerX, layerW, channels, comp);

    // Compute component local bounding box (over real nodes + any overhead/underneath waypoints)
    Rect bounds{
        std::numeric_limits<float>::infinity(),
        std::numeric_limits<float>::infinity(),
        -std::numeric_limits<float>::infinity(),
        -std::numeric_limits<float>::infinity()
    };
    for (uint32_t i = 0; i < n; ++i) {
        const LayoutNode& ln = allNodes[comp.global_nodes[i]];
        bounds.min.x = std::min(bounds.min.x, comp.node_pos[i].x);
        bounds.min.y = std::min(bounds.min.y, comp.node_pos[i].y);
        bounds.max.x = std::max(bounds.max.x, comp.node_pos[i].x + ln.size.x);
        bounds.max.y = std::max(bounds.max.y, comp.node_pos[i].y + ln.size.y);
    }
    comp.local_bounds = bounds;
}

// ============================================================================
// Selection Mode Non-Overlap Nudge Against Unselected Obstacles
// ============================================================================

Vec2 computeSelectionNudge(
    const std::vector<Rect>& movableRects,
    const std::vector<Rect>& obstacleRects) {
    if (movableRects.empty() || obstacleRects.empty()) {
        return Vec2{0.0f, 0.0f};
    }

    auto hasOverlap = [&](Vec2 shift) -> bool {
        for (const Rect& m : movableRects) {
            const Rect shifted{m.min.x + shift.x, m.min.y + shift.y, m.max.x + shift.x, m.max.y + shift.y};
            for (const Rect& o : obstacleRects) {
                if (rectsStrictlyOverlap(shifted, o)) {
                    return true;
                }
            }
        }
        return false;
    };

    if (!hasOverlap(Vec2{0.0f, 0.0f})) {
        return Vec2{0.0f, 0.0f};
    }

    // Gather union bbox of movable items and individual/union obstacle escape shifts
    Rect selUnion = movableRects.front();
    for (const Rect& m : movableRects) {
        selUnion.min.x = std::min(selUnion.min.x, m.min.x);
        selUnion.min.y = std::min(selUnion.min.y, m.min.y);
        selUnion.max.x = std::max(selUnion.max.x, m.max.x);
        selUnion.max.y = std::max(selUnion.max.y, m.max.y);
    }

    std::vector<Vec2> candidates;
    candidates.reserve(obstacleRects.size() * 8 + 8);
    Rect obsUnion{
        std::numeric_limits<float>::infinity(),
        std::numeric_limits<float>::infinity(),
        -std::numeric_limits<float>::infinity(),
        -std::numeric_limits<float>::infinity()
    };

    for (const Rect& o : obstacleRects) {
        if (!rectsStrictlyOverlap(selUnion, o)) continue;
        obsUnion.min.x = std::min(obsUnion.min.x, o.min.x);
        obsUnion.min.y = std::min(obsUnion.min.y, o.min.y);
        obsUnion.max.x = std::max(obsUnion.max.x, o.max.x);
        obsUnion.max.y = std::max(obsUnion.max.y, o.max.y);

        // Single-obstacle escape shifts
        candidates.push_back(Vec2{o.max.x - selUnion.min.x + 1.0f, 0.0f});
        candidates.push_back(Vec2{o.min.x - selUnion.max.x - 1.0f, 0.0f});
        candidates.push_back(Vec2{0.0f, o.max.y - selUnion.min.y + 1.0f});
        candidates.push_back(Vec2{0.0f, o.min.y - selUnion.max.y - 1.0f});

        // Pairwise overlapping-item escape shifts (for smaller minimal nudges)
        for (const Rect& m : movableRects) {
            if (!rectsStrictlyOverlap(m, o)) continue;
            candidates.push_back(Vec2{o.max.x - m.min.x + 1.0f, 0.0f});
            candidates.push_back(Vec2{o.min.x - m.max.x - 1.0f, 0.0f});
            candidates.push_back(Vec2{0.0f, o.max.y - m.min.y + 1.0f});
            candidates.push_back(Vec2{0.0f, o.min.y - m.max.y - 1.0f});
        }
    }

    if (std::isfinite(obsUnion.min.x)) {
        candidates.push_back(Vec2{obsUnion.max.x - selUnion.min.x + 1.0f, 0.0f});
        candidates.push_back(Vec2{obsUnion.min.x - selUnion.max.x - 1.0f, 0.0f});
        candidates.push_back(Vec2{0.0f, obsUnion.max.y - selUnion.min.y + 1.0f});
        candidates.push_back(Vec2{0.0f, obsUnion.min.y - selUnion.max.y - 1.0f});
    }

    std::sort(candidates.begin(), candidates.end(), [](Vec2 a, Vec2 b) {
        const int64_t qda = quantizeKey(static_cast<double>(a.x) * a.x + static_cast<double>(a.y) * a.y);
        const int64_t qdb = quantizeKey(static_cast<double>(b.x) * b.x + static_cast<double>(b.y) * b.y);
        if (qda != qdb) return qda < qdb;
        const int64_t qya = quantizeKey(a.y);
        const int64_t qyb = quantizeKey(b.y);
        if (qya != qyb) return qya < qyb;
        return a.x < b.x;
    });

    for (const Vec2& cand : candidates) {
        const float dist = std::hypot(cand.x, cand.y);
        if (dist > kMaxSelectionNudgeDist) break;
        if (!hasOverlap(cand)) {
            return cand;
        }
    }

    return Vec2{0.0f, 0.0f};
}

} // namespace

// ============================================================================
// Public Entry Point: Abstract Auto-Layout
// ============================================================================

AutoLayoutResult computeAbstractAutoLayout(
    const std::vector<LayoutNode>& nodes,
    const std::vector<LayoutEdge>& edges,
    const AutoLayoutOptions& options) {
    AutoLayoutResult result;
    if (nodes.empty()) {
        return result;
    }

    std::vector<uint32_t> movableIndices;
    std::vector<uint32_t> fixedIndices;
    movableIndices.reserve(nodes.size());
    for (uint32_t i = 0; i < nodes.size(); ++i) {
        if (nodes[i].is_movable) {
            movableIndices.push_back(i);
        } else {
            fixedIndices.push_back(i);
        }
    }
    if (movableIndices.empty()) {
        return result;
    }
    const bool selectionMode = !fixedIndices.empty();

    // Compute pre-layout bounding-box centroid of movable items
    Rect preMovableBounds{
        std::numeric_limits<float>::infinity(),
        std::numeric_limits<float>::infinity(),
        -std::numeric_limits<float>::infinity(),
        -std::numeric_limits<float>::infinity()
    };
    for (uint32_t idx : movableIndices) {
        const LayoutNode& ln = nodes[idx];
        const Vec2 p = ln.initial_pos.isFinite() ? ln.initial_pos : Vec2{0.0f, 0.0f};
        preMovableBounds.min.x = std::min(preMovableBounds.min.x, p.x);
        preMovableBounds.min.y = std::min(preMovableBounds.min.y, p.y);
        preMovableBounds.max.x = std::max(preMovableBounds.max.x, p.x + ln.size.x);
        preMovableBounds.max.y = std::max(preMovableBounds.max.y, p.y + ln.size.y);
    }
    const Vec2 preCenter{
        0.5f * (preMovableBounds.min.x + preMovableBounds.max.x),
        0.5f * (preMovableBounds.min.y + preMovableBounds.max.y)
    };

    // Build undirected adjacency among movable nodes for WCC decomposition
    std::vector<std::vector<uint32_t>> undirAdj(nodes.size());
    std::vector<uint32_t> boundaryEdges;
    for (uint32_t ei = 0; ei < edges.size(); ++ei) {
        const LayoutEdge& e = edges[ei];
        if (e.from_node >= nodes.size() || e.to_node >= nodes.size()) continue;
        const bool fromMov = nodes[e.from_node].is_movable;
        const bool toMov = nodes[e.to_node].is_movable;
        if (fromMov && toMov) {
            if (e.from_node != e.to_node) {
                undirAdj[e.from_node].push_back(e.to_node);
                undirAdj[e.to_node].push_back(e.from_node);
            }
        } else if (fromMov != toMov) {
            boundaryEdges.push_back(ei);
        }
    }

    // 1. Partition movable items into Weakly Connected Components (WCCs)
    std::vector<int> compOfNode(nodes.size(), -1);
    std::vector<CompContext> components;

    for (uint32_t seed : movableIndices) {
        if (compOfNode[seed] != -1) continue;
        const int cid = static_cast<int>(components.size());
        components.emplace_back();
        CompContext& comp = components.back();

        std::queue<uint32_t> q;
        compOfNode[seed] = cid;
        q.push(seed);
        while (!q.empty()) {
            const uint32_t u = q.front();
            q.pop();
            comp.global_nodes.push_back(u);
            for (uint32_t v : undirAdj[u]) {
                if (compOfNode[v] == -1) {
                    compOfNode[v] = cid;
                    q.push(v);
                }
            }
        }

        // Canonical node order inside component (by LayoutItemKey for total determinism)
        std::sort(comp.global_nodes.begin(), comp.global_nodes.end(), [&](uint32_t a, uint32_t b) {
            return nodes[a].key < nodes[b].key;
        });
        comp.min_key = nodes[comp.global_nodes.front()].key;

        float mnY = std::numeric_limits<float>::infinity();
        float mxY = -std::numeric_limits<float>::infinity();
        for (uint32_t gn : comp.global_nodes) {
            const Vec2 p = nodes[gn].initial_pos.isFinite() ? nodes[gn].initial_pos : Vec2{0.0f, 0.0f};
            mnY = std::min(mnY, p.y);
            mxY = std::max(mxY, p.y + nodes[gn].size.y);
        }
        comp.pre_bbox_center_y = 0.5f * (mnY + mxY);
        comp.ext_anchors.resize(comp.global_nodes.size());
    }

    // Sort components deterministically by pre-layout Y centroid, tie-break by min_key
    std::vector<size_t> compOrder(components.size());
    std::iota(compOrder.begin(), compOrder.end(), 0);
    std::sort(compOrder.begin(), compOrder.end(), [&](size_t a, size_t b) {
        const auto& ca = components[a];
        const auto& cb = components[b];
        const int64_t qa = quantizeKey(ca.pre_bbox_center_y);
        const int64_t qb = quantizeKey(cb.pre_bbox_center_y);
        if (qa != qb) {
            return qa < qb;
        }
        return ca.min_key < cb.min_key;
    });

    std::vector<CompContext> sortedComps;
    sortedComps.reserve(components.size());
    std::vector<int> oldToNewComp(components.size(), 0);
    for (size_t newIdx = 0; newIdx < compOrder.size(); ++newIdx) {
        oldToNewComp[compOrder[newIdx]] = static_cast<int>(newIdx);
        sortedComps.push_back(std::move(components[compOrder[newIdx]]));
    }
    components = std::move(sortedComps);

    // Map global node index -> (compIdx, localIdx)
    std::vector<int> nodeCompIdx(nodes.size(), -1);
    std::vector<uint32_t> nodeLocalIdx(nodes.size(), 0);
    for (size_t ci = 0; ci < components.size(); ++ci) {
        for (uint32_t li = 0; li < components[ci].global_nodes.size(); ++li) {
            const uint32_t gn = components[ci].global_nodes[li];
            nodeCompIdx[gn] = static_cast<int>(ci);
            nodeLocalIdx[gn] = li;
        }
    }

    // Assign internal edges (bundled by ordered pair (u, v)) and self-loops to components
    std::vector<std::unordered_map<uint64_t, uint32_t>> pairToDiEdge(components.size());
    for (uint32_t ei = 0; ei < edges.size(); ++ei) {
        const LayoutEdge& e = edges[ei];
        if (e.from_node >= nodes.size() || e.to_node >= nodes.size()) continue;
        const int cu = nodeCompIdx[e.from_node];
        const int cv = nodeCompIdx[e.to_node];
        if (cu != -1 && cu == cv) {
            CompContext& comp = components[static_cast<size_t>(cu)];
            const uint32_t lu = nodeLocalIdx[e.from_node];
            const uint32_t lv = nodeLocalIdx[e.to_node];
            if (lu == lv) {
                comp.self_loops.push_back(ei);
                continue;
            }
            const uint64_t pairKey = (static_cast<uint64_t>(lu) << 32) | lv;
            auto& pmap = pairToDiEdge[static_cast<size_t>(cu)];
            auto it = pmap.find(pairKey);
            if (it == pmap.end()) {
                DiEdge de;
                de.id = static_cast<uint32_t>(comp.di_edges.size());
                de.orig_u = lu;
                de.orig_v = lv;
                de.dag_u = lu;
                de.dag_v = lv;
                de.total_flow = std::max(0.0, e.solved_flow);
                de.weight = 1.0;
                de.wire_indices.push_back(ei);
                pmap[pairKey] = de.id;
                comp.di_edges.push_back(std::move(de));
            } else {
                DiEdge& de = comp.di_edges[it->second];
                de.total_flow += std::max(0.0, e.solved_flow);
                de.weight += 1.0;
                de.wire_indices.push_back(ei);
            }
        } else if (cu != -1 && cv == -1) {
            // Selected -> Unselected
            const LayoutNode& target = nodes[e.to_node];
            const Vec2 ac{target.initial_pos.x + target.size.x * 0.5f,
                          target.initial_pos.y + target.size.y * 0.5f};
            components[static_cast<size_t>(cu)].ext_anchors[nodeLocalIdx[e.from_node]].push_back(
                ExtAnchorHint{ac, /*is_incoming=*/false});
        } else if (cu == -1 && cv != -1) {
            // Unselected -> Selected
            const LayoutNode& src = nodes[e.from_node];
            const Vec2 ac{src.initial_pos.x + src.size.x * 0.5f,
                          src.initial_pos.y + src.size.y * 0.5f};
            components[static_cast<size_t>(cv)].ext_anchors[nodeLocalIdx[e.to_node]].push_back(
                ExtAnchorHint{ac, /*is_incoming=*/true});
        }
    }

    // Canonicalize component edge and self-loop ordering for input-permutation determinism
    for (auto& comp : components) {
        std::sort(comp.di_edges.begin(), comp.di_edges.end(), [](const DiEdge& a, const DiEdge& b) {
            if (a.orig_u != b.orig_u) return a.orig_u < b.orig_u;
            return a.orig_v < b.orig_v;
        });
        for (uint32_t i = 0; i < comp.di_edges.size(); ++i) {
            comp.di_edges[i].id = i;
            auto& ws = comp.di_edges[i].wire_indices;
            std::sort(ws.begin(), ws.end(), [&](uint32_t ia, uint32_t ib) {
                const LayoutEdge& ea = edges[ia];
                const LayoutEdge& eb = edges[ib];
                if (ea.from_pin_order != eb.from_pin_order) return ea.from_pin_order < eb.from_pin_order;
                if (ea.to_pin_order != eb.to_pin_order) return ea.to_pin_order < eb.to_pin_order;
                if (ea.key.is_crossing != eb.key.is_crossing) return ea.key.is_crossing < eb.key.is_crossing;
                return ea.key.connection_id < eb.key.connection_id;
            });
        }
        std::sort(comp.self_loops.begin(), comp.self_loops.end(), [&](uint32_t ia, uint32_t ib) {
            const LayoutEdge& ea = edges[ia];
            const LayoutEdge& eb = edges[ib];
            if (nodes[ea.from_node].key != nodes[eb.from_node].key) {
                return nodes[ea.from_node].key < nodes[eb.from_node].key;
            }
            if (ea.from_pin_order != eb.from_pin_order) return ea.from_pin_order < eb.from_pin_order;
            return ea.key.connection_id < eb.key.connection_id;
        });
    }

    // 2. Run Sugiyama pipeline independently on each component
    for (auto& comp : components) {
        layoutComponent(nodes, edges, options, preCenter, comp);
        result.reversed_edge_count += comp.reversed_edges;
        result.final_crossing_count += comp.final_crossings;
        result.layer_count = std::max(result.layer_count, comp.layer_count);
    }

    // 3. Pack multi-node components vertically + 2D shelf packing when > 4 isolated single-node islands
    std::vector<size_t> multiComps;
    std::vector<size_t> singleComps;
    for (size_t ci = 0; ci < components.size(); ++ci) {
        if (components[ci].global_nodes.size() == 1 && components[ci].self_loops.empty()) {
            singleComps.push_back(ci);
        } else {
            multiComps.push_back(ci);
        }
    }

    const bool shelfPackSingles = (singleComps.size() > 4);
    std::vector<Vec2> compOffsets(components.size(), Vec2{0.0f, 0.0f});
    float cursorY = 0.0f;
    float mainWidth = 0.0f;

    auto stackComponent = [&](size_t ci) {
        const Rect& lb = components[ci].local_bounds;
        const float ox = -lb.min.x;
        const float oy = cursorY - lb.min.y;
        compOffsets[ci] = Vec2{ox, oy};
        mainWidth = std::max(mainWidth, lb.width());
        cursorY += lb.height() + options.component_gap_y;
    };

    if (!shelfPackSingles) {
        for (size_t ci = 0; ci < components.size(); ++ci) {
            stackComponent(ci);
        }
    } else {
        for (size_t ci : multiComps) {
            stackComponent(ci);
        }
        const float rowMaxW = std::max(800.0f, mainWidth);
        float shelfX = 0.0f;
        float shelfRowH = 0.0f;
        for (size_t ci : singleComps) {
            const Rect& lb = components[ci].local_bounds;
            const float w = lb.width();
            const float h = lb.height();
            if (shelfX > 0.0f && shelfX + w > rowMaxW) {
                cursorY += shelfRowH + options.node_gap_y;
                shelfX = 0.0f;
                shelfRowH = 0.0f;
            }
            compOffsets[ci] = Vec2{shelfX - lb.min.x, cursorY - lb.min.y};
            shelfX += w + options.base_layer_gap * 0.6f;
            shelfRowH = std::max(shelfRowH, h);
        }
    }

    // Assemble packed positions & waypoints
    std::vector<Vec2> finalPos(nodes.size(), Vec2{0.0f, 0.0f});
    std::vector<std::pair<uint32_t, std::vector<Vec2>>> packedEdgeWaypoints;
    packedEdgeWaypoints.reserve(edges.size());

    Rect packedBounds{
        std::numeric_limits<float>::infinity(),
        std::numeric_limits<float>::infinity(),
        -std::numeric_limits<float>::infinity(),
        -std::numeric_limits<float>::infinity()
    };

    for (size_t ci = 0; ci < components.size(); ++ci) {
        const auto& comp = components[ci];
        const Vec2 off = compOffsets[ci];
        for (size_t li = 0; li < comp.global_nodes.size(); ++li) {
            const uint32_t gn = comp.global_nodes[li];
            finalPos[gn] = comp.node_pos[li] + off;
            packedBounds.min.x = std::min(packedBounds.min.x, finalPos[gn].x);
            packedBounds.min.y = std::min(packedBounds.min.y, finalPos[gn].y);
            packedBounds.max.x = std::max(packedBounds.max.x, finalPos[gn].x + nodes[gn].size.x);
            packedBounds.max.y = std::max(packedBounds.max.y, finalPos[gn].y + nodes[gn].size.y);
        }
        for (const auto& [geIdx, wps] : comp.wire_waypoints) {
            std::vector<Vec2> shifted;
            shifted.reserve(wps.size());
            for (const Vec2& p : wps) {
                shifted.push_back(p + off);
            }
            packedEdgeWaypoints.emplace_back(geIdx, std::move(shifted));
        }
    }

    // 4. Global translation: preserve centroid (Whole Canvas / Selection) or anchor at (0, 0)
    Vec2 globalShift{0.0f, 0.0f};
    if (options.preserve_centroid || selectionMode) {
        const Vec2 packedCenter{
            0.5f * (packedBounds.min.x + packedBounds.max.x),
            0.5f * (packedBounds.min.y + packedBounds.max.y)
        };
        globalShift = preCenter - packedCenter;
    } else {
        globalShift = Vec2{-packedBounds.min.x, -packedBounds.min.y};
    }

    if (options.snap_to_grid && options.grid_snap_size > 0.0f) {
        const float step = grid_snap::clampGridSnapSize(options.grid_snap_size);
        globalShift.x = snapCoord(globalShift.x, step);
        globalShift.y = snapCoord(globalShift.y, step);
    }

    // 5. Selection Mode: non-overlap nudge against unselected AABBs (padded by node_gap_y * 0.5)
    if (selectionMode) {
        std::vector<Rect> movableRects;
        movableRects.reserve(movableIndices.size());
        for (uint32_t idx : movableIndices) {
            movableRects.push_back(makeNodeRect(finalPos[idx] + globalShift, nodes[idx].size));
        }
        const float obsPad = options.node_gap_y * 0.5f;
        std::vector<Rect> obstacleRects;
        obstacleRects.reserve(fixedIndices.size());
        for (uint32_t idx : fixedIndices) {
            const Vec2 p = nodes[idx].initial_pos.isFinite() ? nodes[idx].initial_pos : Vec2{0.0f, 0.0f};
            obstacleRects.push_back(makeNodeRect(p, nodes[idx].size, obsPad));
        }

        Vec2 nudge = computeSelectionNudge(movableRects, obstacleRects);
        if (options.snap_to_grid && options.grid_snap_size > 0.0f && (nudge.x != 0.0f || nudge.y != 0.0f)) {
            const float step = grid_snap::clampGridSnapSize(options.grid_snap_size);
            if (nudge.x > 0.0f) nudge.x = std::ceil(nudge.x / step) * step;
            else if (nudge.x < 0.0f) nudge.x = std::floor(nudge.x / step) * step;
            if (nudge.y > 0.0f) nudge.y = std::ceil(nudge.y / step) * step;
            else if (nudge.y < 0.0f) nudge.y = std::floor(nudge.y / step) * step;
        }
        globalShift = globalShift + nudge;
    }

    // 6. Populate final AutoLayoutResult
    result.item_positions.reserve(movableIndices.size());
    Rect finalBounds{
        std::numeric_limits<float>::infinity(),
        std::numeric_limits<float>::infinity(),
        -std::numeric_limits<float>::infinity(),
        -std::numeric_limits<float>::infinity()
    };
    for (uint32_t idx : movableIndices) {
        const Vec2 p = finalPos[idx] + globalShift;
        result.item_positions.emplace_back(nodes[idx].key, p);
        finalBounds.min.x = std::min(finalBounds.min.x, p.x);
        finalBounds.min.y = std::min(finalBounds.min.y, p.y);
        finalBounds.max.x = std::max(finalBounds.max.x, p.x + nodes[idx].size.x);
        finalBounds.max.y = std::max(finalBounds.max.y, p.y + nodes[idx].size.y);
    }
    std::sort(result.item_positions.begin(), result.item_positions.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    result.bounding_box = std::isfinite(finalBounds.min.x) ? finalBounds : Rect{};

    result.edge_waypoints.reserve(packedEdgeWaypoints.size() + boundaryEdges.size());
    for (auto& [geIdx, wps] : packedEdgeWaypoints) {
        for (Vec2& p : wps) {
            p = p + globalShift;
        }
        result.edge_waypoints.emplace_back(edges[geIdx].key, std::move(wps));
    }

    // Clear stale waypoints on selection boundary edges
    if (selectionMode) {
        for (uint32_t beIdx : boundaryEdges) {
            if (edges[beIdx].had_existing_waypoints) {
                result.edge_waypoints.emplace_back(edges[beIdx].key, std::vector<Vec2>{});
            }
        }
    }

    return result;
}

// ============================================================================
// Public Entry Point: Canvas Projection (Subgraph-Aware)
// ============================================================================

AutoLayoutResult computeCanvasAutoLayout(
    const FactoryGraph& graph,
    const FactorySolver* solver,
    uint64_t activeSubgraphId,
    std::span<const LayoutItemKey> selectedItems,
    const AutoLayoutOptions& options) {
    const float portalWidthHint = (options.density == NodeDensity::Minimal)
        ? NodeLayoutMetrics::kTerminalWidthCompact
        : NodeLayoutMetrics::kTerminalWidthDefault;
    const SubgraphCanvasView view = buildSubgraphCanvasView(
        graph, solver, activeSubgraphId, portalWidthHint);

    const GameData& pkg = graph.getGameData();

    std::vector<LayoutNode> layoutNodes;
    std::unordered_map<LayoutItemKey, uint32_t> itemKeyToIndex;
    std::unordered_map<PortLookupKey, PinAnchorInfo, PortLookupKeyHash> pinAnchors;

    const size_t totalCanvasItems =
        view.direct_node_ids.size() + view.subgraph_cards.size() + view.portals.size();
    if (totalCanvasItems == 0) {
        return {};
    }
    layoutNodes.reserve(totalCanvasItems);
    itemKeyToIndex.reserve(totalCanvasItems);

    // 1. Project direct RealNodes
    for (uint64_t nodeId : view.direct_node_ids) {
        const Node* node = graph.getNode(nodeId);
        if (!node) continue;

        const gamedata::NodeEval* nodeEval = graph.getNodeEval(node->id);
        const gamedata::NodeMetricsResult* nodeMetrics = solver ? solver->getNodeMetrics(node->id) : nullptr;
        gamedata::EvaluatedNodeView nodeView;
        bool hasNodeView = false;
        if (!node->isVirtualTerminal() && !node->is_unresolved &&
            options.density != NodeDensity::Minimal && nodeEval != nullptr) {
            const double solvedCraftsPerSec = (nodeEval->craft_time_s > 1e-9)
                ? (node->machine_count / nodeEval->craft_time_s)
                : 0.0;
            nodeView = gamedata::evaluateNodeView(
                pkg, node->machine_key, node->selected_recipe_key,
                *nodeEval, nodeMetrics, node->machine_count, solvedCraftsPerSec,
                graph.getResolvedGlobals());
            hasNodeView = true;
        }

        const bool hasInputGlyph = nodeSideHasConstraintGlyphLocal(graph, *node, true);
        const bool hasOutputGlyph = nodeSideHasConstraintGlyphLocal(graph, *node, false);

        const NodeLayout nl = computeNodeLayout(
            *node, pkg, options.density, nodeEval, hasNodeView ? &nodeView : nullptr,
            hasInputGlyph, hasOutputGlyph);

        LayoutNode ln;
        ln.index = static_cast<uint32_t>(layoutNodes.size());
        ln.key = LayoutItemKey{LayoutItemKind::RealNode, node->id};
        ln.initial_pos = node->position.isFinite() ? node->position : Vec2{0.0f, 0.0f};
        ln.size = nl.size;

        auto checkPortOutsideLabel = [&](const Port& p, bool isInput) -> bool {
            const bool isConnected = !graph.getConnectionsForPort(p.id).empty();
            const ConstraintMode resolvedMode = solver ? solver->getResolvedConstraintMode(p.id) : p.constraint_mode;
            const double goalSat = solver ? solver->getGoalSaturation(p.id) : -1.0;
            const bool isBottlenecked = solver ? solver->isGoalBottlenecked(p.id) : false;
            const bool isBindingCap = solver ? solver->isPortBindingCap(p.id) : false;
            const bool hasErr = !p.constraint_expr_error.empty();
            const PinVisualState vis = resolvePinVisualState(
                isInput, isConnected, p.user_constraint, p.constraint_mode,
                resolvedMode, p.excess_rate, goalSat, isBottlenecked, isBindingCap, hasErr);
            return vis.show_outside_label;
        };

        if (node->isVirtualTerminal()) {
            const bool isSource = (node->kind == NodeKind::ResourceSource);
            ln.is_source_affinity = isSource;
            ln.is_sink_affinity = !isSource;
            if (isSource && !node->output_ports.empty() && !nl.outputPinRects.empty()) {
                if (const Port* p = graph.getPort(node->output_ports.front())) {
                    const PinRowGeometry g = computePinRowGeometry(
                        nl.outputPinRects.front(), /*isInput=*/false, nl.size.x, /*showLabel=*/false, hasOutputGlyph);
                    pinAnchors[PortLookupKey{LayoutItemKind::RealNode, node->id, p->id, {}, true}] =
                        PinAnchorInfo{g.socketCenter.y, 0u, 1u};
                    ln.has_right_outside_label = checkPortOutsideLabel(*p, false);
                    ln.is_constrained_source = (p->user_constraint >= 0.0 || !p->constraint_expr.empty());
                }
            } else if (!isSource && !node->input_ports.empty() && !nl.inputPinRects.empty()) {
                if (const Port* p = graph.getPort(node->input_ports.front())) {
                    const PinRowGeometry g = computePinRowGeometry(
                        nl.inputPinRects.front(), /*isInput=*/true, nl.size.x, /*showLabel=*/false, hasInputGlyph);
                    pinAnchors[PortLookupKey{LayoutItemKind::RealNode, node->id, p->id, {}, false}] =
                        PinAnchorInfo{g.socketCenter.y, 0u, 1u};
                    ln.has_left_outside_label = checkPortOutsideLabel(*p, true);
                }
            }
        } else {
            uint32_t inIdx = 0;
            for (uint64_t pid : node->input_ports) {
                const Port* p = graph.getPort(pid);
                if (!p || !p->active || p->resource_key.empty() || !pkg.findResource(p->resource_key)) {
                    continue;
                }
                if (inIdx >= nl.inputPinRects.size()) break;
                const PinRowGeometry g = computePinRowGeometry(
                    nl.inputPinRects[inIdx], /*isInput=*/true, nl.size.x, nl.showResourceNames, hasInputGlyph);
                pinAnchors[PortLookupKey{LayoutItemKind::RealNode, node->id, p->id, {}, false}] =
                    PinAnchorInfo{g.socketCenter.y, inIdx, static_cast<uint32_t>(nl.inputPinRects.size())};
                if (checkPortOutsideLabel(*p, true)) {
                    ln.has_left_outside_label = true;
                }
                if (graph.getConnectionsForPort(p->id).empty() &&
                    (p->user_constraint >= 0.0 || !p->constraint_expr.empty())) {
                    ln.has_constrained_unwired_input = true;
                }
                ++inIdx;
            }

            uint32_t outIdx = 0;
            bool anyConstrainedOutput = false;
            for (uint64_t pid : node->output_ports) {
                const Port* p = graph.getPort(pid);
                if (!p || !p->active || p->resource_key.empty() || !pkg.findResource(p->resource_key)) {
                    continue;
                }
                if (outIdx >= nl.outputPinRects.size()) break;
                const PinRowGeometry g = computePinRowGeometry(
                    nl.outputPinRects[outIdx], /*isInput=*/false, nl.size.x, nl.showResourceNames, hasOutputGlyph);
                pinAnchors[PortLookupKey{LayoutItemKind::RealNode, node->id, p->id, {}, true}] =
                    PinAnchorInfo{g.socketCenter.y, outIdx, static_cast<uint32_t>(nl.outputPinRects.size())};
                if (checkPortOutsideLabel(*p, false)) {
                    ln.has_right_outside_label = true;
                }
                if (p->user_constraint >= 0.0 || !p->constraint_expr.empty()) {
                    anyConstrainedOutput = true;
                }
                ++outIdx;
            }

            ln.is_source_affinity = (inIdx == 0 && outIdx > 0);
            ln.is_sink_affinity = (outIdx == 0 && inIdx > 0);
            if (ln.is_source_affinity) {
                const bool hasMachineConstraint =
                    (node->machine_constraint >= 0.0 || !node->machine_constraint_expr.empty());
                ln.is_constrained_source = hasMachineConstraint || anyConstrainedOutput;
            }
        }

        itemKeyToIndex[ln.key] = ln.index;
        layoutNodes.push_back(ln);
    }

    // 2. Project direct child Subgraph Cards
    for (const SubgraphCardView& card : view.subgraph_cards) {
        const Subgraph* sg = graph.getSubgraph(card.subgraph_id);
        if (!sg) continue;

        const NodeLayout nl = computeSubgraphCardLayout(card, options.density);
        const bool hasInputGlyph = subgraphSideHasConstraintGlyphLocal(card, true);
        const bool hasOutputGlyph = subgraphSideHasConstraintGlyphLocal(card, false);

        LayoutNode ln;
        ln.index = static_cast<uint32_t>(layoutNodes.size());
        ln.key = LayoutItemKey{LayoutItemKind::SubgraphCard, sg->id};
        ln.initial_pos = sg->position.isFinite() ? sg->position : Vec2{0.0f, 0.0f};
        ln.size = nl.size;
        ln.is_source_affinity = (card.input_pins.empty() && !card.output_pins.empty());
        ln.is_sink_affinity = (card.output_pins.empty() && !card.input_pins.empty());

        for (uint32_t i = 0; i < card.input_pins.size() && i < nl.inputPinRects.size(); ++i) {
            const ProxyPinView& pin = card.input_pins[i];
            const PinRowGeometry g = computePinRowGeometry(
                nl.inputPinRects[i], /*isInput=*/true, nl.size.x, nl.showResourceNames, hasInputGlyph);
            pinAnchors[PortLookupKey{LayoutItemKind::SubgraphCard, sg->id, 0, pin.resource_key, false}] =
                PinAnchorInfo{g.socketCenter.y, i, static_cast<uint32_t>(nl.inputPinRects.size())};
            if (resolveProxyPinVisualState(pin).show_outside_label) {
                ln.has_left_outside_label = true;
            }
            if (!pin.has_crossing_wires && pin.has_constraint) {
                ln.has_constrained_unwired_input = true;
            }
        }
        for (uint32_t i = 0; i < card.output_pins.size() && i < nl.outputPinRects.size(); ++i) {
            const ProxyPinView& pin = card.output_pins[i];
            const PinRowGeometry g = computePinRowGeometry(
                nl.outputPinRects[i], /*isInput=*/false, nl.size.x, nl.showResourceNames, hasOutputGlyph);
            pinAnchors[PortLookupKey{LayoutItemKind::SubgraphCard, sg->id, 0, pin.resource_key, true}] =
                PinAnchorInfo{g.socketCenter.y, i, static_cast<uint32_t>(nl.outputPinRects.size())};
            if (resolveProxyPinVisualState(pin).show_outside_label) {
                ln.has_right_outside_label = true;
            }
            if (ln.is_source_affinity && pin.has_constraint) {
                ln.is_constrained_source = true;
            }
        }

        itemKeyToIndex[ln.key] = ln.index;
        layoutNodes.push_back(ln);
    }

    // 3. Project Boundary Portals (non-empty only inside nested subgraphs)
    for (const BoundaryPortalView& portal : view.portals) {
        const NodeLayout nl = computePortalCardLayout(portal, options.density);

        LayoutNode ln;
        ln.index = static_cast<uint32_t>(layoutNodes.size());
        ln.key = LayoutItemKey{LayoutItemKind::BoundaryPortal, portal.peer_port_id};
        ln.initial_pos = portal.position.isFinite() ? portal.position : Vec2{0.0f, 0.0f};
        ln.size = nl.size;
        ln.pin_to_left_border = portal.is_incoming;
        ln.pin_to_right_border = !portal.is_incoming;
        ln.is_source_affinity = portal.is_incoming;
        ln.is_constrained_source = portal.is_incoming;
        ln.is_sink_affinity = !portal.is_incoming;

        if (portal.is_incoming && !nl.outputPinRects.empty()) {
            const PinRowGeometry g = computePinRowGeometry(
                nl.outputPinRects.front(), /*isInput=*/false, nl.size.x, /*showLabel=*/false, /*hasGlyphSpace=*/false);
            pinAnchors[PortLookupKey{LayoutItemKind::BoundaryPortal, portal.peer_port_id, portal.peer_port_id, {}, true}] =
                PinAnchorInfo{g.socketCenter.y, 0u, 1u};
        } else if (!portal.is_incoming && !nl.inputPinRects.empty()) {
            const PinRowGeometry g = computePinRowGeometry(
                nl.inputPinRects.front(), /*isInput=*/true, nl.size.x, /*showLabel=*/false, /*hasGlyphSpace=*/false);
            pinAnchors[PortLookupKey{LayoutItemKind::BoundaryPortal, portal.peer_port_id, portal.peer_port_id, {}, false}] =
                PinAnchorInfo{g.socketCenter.y, 0u, 1u};
        }

        itemKeyToIndex[ln.key] = ln.index;
        layoutNodes.push_back(ln);
    }

    // 4. Determine Selection Mode vs Whole-Canvas Mode
    std::unordered_set<uint32_t> validSelectedIndices;
    for (const LayoutItemKey& k : selectedItems) {
        if (auto it = itemKeyToIndex.find(k); it != itemKeyToIndex.end()) {
            validSelectedIndices.insert(it->second);
        }
    }
    if (validSelectedIndices.size() >= 2) {
        for (uint32_t i = 0; i < layoutNodes.size(); ++i) {
            layoutNodes[i].is_movable = (validSelectedIndices.count(i) > 0);
        }
    }

    // 5. Project Direct Connections & Crossing/Bundled Visual Links
    std::vector<LayoutEdge> layoutEdges;
    layoutEdges.reserve(view.direct_connection_ids.size() + view.visual_links.size());

    auto resolveVisualEndpoint = [&](const VisualEndpointKey& ep,
                                     uint32_t& outNodeIdx,
                                     PinAnchorInfo& outPin) -> bool {
        switch (ep.kind) {
            case VisualEndpointKind::RealPort: {
                const Port* p = graph.getPort(ep.id);
                if (!p) return false;
                const auto it = itemKeyToIndex.find(LayoutItemKey{LayoutItemKind::RealNode, p->node_id});
                if (it == itemKeyToIndex.end()) return false;
                outNodeIdx = it->second;
                const auto pit = pinAnchors.find(
                    PortLookupKey{LayoutItemKind::RealNode, p->node_id, p->id, {}, ep.is_output});
                outPin = (pit != pinAnchors.end())
                    ? pit->second
                    : PinAnchorInfo{layoutNodes[outNodeIdx].size.y * 0.5f, 0u, 1u};
                return true;
            }
            case VisualEndpointKind::SubgraphProxyPin: {
                const auto it = itemKeyToIndex.find(LayoutItemKey{LayoutItemKind::SubgraphCard, ep.id});
                if (it == itemKeyToIndex.end()) return false;
                outNodeIdx = it->second;
                const auto pit = pinAnchors.find(
                    PortLookupKey{LayoutItemKind::SubgraphCard, ep.id, 0, ep.resource_key, ep.is_output});
                outPin = (pit != pinAnchors.end())
                    ? pit->second
                    : PinAnchorInfo{layoutNodes[outNodeIdx].size.y * 0.5f, 0u, 1u};
                return true;
            }
            case VisualEndpointKind::BoundaryPortal: {
                const auto it = itemKeyToIndex.find(LayoutItemKey{LayoutItemKind::BoundaryPortal, ep.id});
                if (it == itemKeyToIndex.end()) return false;
                outNodeIdx = it->second;
                const auto pit = pinAnchors.find(
                    PortLookupKey{LayoutItemKind::BoundaryPortal, ep.id, ep.id, {}, ep.is_output});
                outPin = (pit != pinAnchors.end())
                    ? pit->second
                    : PinAnchorInfo{layoutNodes[outNodeIdx].size.y * 0.5f, 0u, 1u};
                return true;
            }
        }
        return false;
    };

    // Sort direct connections deterministically by ID
    std::vector<uint64_t> sortedConnIds = view.direct_connection_ids;
    std::sort(sortedConnIds.begin(), sortedConnIds.end());

    for (uint64_t connId : sortedConnIds) {
        const Connection* conn = graph.getConnection(connId);
        if (!conn) continue;
        const Port* fp = graph.getPort(conn->from_port);
        const Port* tp = graph.getPort(conn->to_port);
        if (!fp || !tp) continue;

        const auto fromIt = itemKeyToIndex.find(LayoutItemKey{LayoutItemKind::RealNode, fp->node_id});
        const auto toIt = itemKeyToIndex.find(LayoutItemKey{LayoutItemKind::RealNode, tp->node_id});
        if (fromIt == itemKeyToIndex.end() || toIt == itemKeyToIndex.end()) continue;

        const auto fromPinIt = pinAnchors.find(
            PortLookupKey{LayoutItemKind::RealNode, fp->node_id, fp->id, {}, true});
        const auto toPinIt = pinAnchors.find(
            PortLookupKey{LayoutItemKind::RealNode, tp->node_id, tp->id, {}, false});
        const PinAnchorInfo fromPin = (fromPinIt != pinAnchors.end())
            ? fromPinIt->second
            : PinAnchorInfo{layoutNodes[fromIt->second].size.y * 0.5f, 0u, 1u};
        const PinAnchorInfo toPin = (toPinIt != pinAnchors.end())
            ? toPinIt->second
            : PinAnchorInfo{layoutNodes[toIt->second].size.y * 0.5f, 0u, 1u};

        LayoutEdge le;
        le.index = static_cast<uint32_t>(layoutEdges.size());
        le.key.is_crossing = false;
        le.key.connection_id = conn->id;
        le.from_node = fromIt->second;
        le.to_node = toIt->second;
        le.from_pin_local_y = fromPin.local_y;
        le.to_pin_local_y = toPin.local_y;
        le.from_pin_order = fromPin.order;
        le.to_pin_order = toPin.order;
        le.from_pin_count = fromPin.count;
        le.to_pin_count = toPin.count;
        le.solved_flow = conn->rate;
        le.is_active_wire = (conn->state == WireState::OK);
        le.had_existing_waypoints = !conn->waypoints.empty() || conn->label_waypoint_index.has_value();
        layoutEdges.push_back(std::move(le));
    }

    for (const VisualLinkView& vl : view.visual_links) {
        uint32_t fromIdx = 0;
        uint32_t toIdx = 0;
        PinAnchorInfo fromPin{};
        PinAnchorInfo toPin{};
        if (!resolveVisualEndpoint(vl.key.from, fromIdx, fromPin) ||
            !resolveVisualEndpoint(vl.key.to, toIdx, toPin)) {
            continue;
        }
        const CrossingWaypointData* existingWp = graph.getCrossingWaypoints(vl.key);

        LayoutEdge le;
        le.index = static_cast<uint32_t>(layoutEdges.size());
        le.key.is_crossing = true;
        le.key.crossing_key = vl.key;
        le.from_node = fromIdx;
        le.to_node = toIdx;
        le.from_pin_local_y = fromPin.local_y;
        le.to_pin_local_y = toPin.local_y;
        le.from_pin_order = fromPin.order;
        le.to_pin_order = toPin.order;
        le.from_pin_count = fromPin.count;
        le.to_pin_count = toPin.count;
        le.solved_flow = vl.total_rate;
        le.is_active_wire = (vl.aggregate_state == WireState::OK);
        le.had_existing_waypoints = (existingWp != nullptr &&
                                     (!existingWp->waypoints.empty() || existingWp->label_waypoint_index.has_value()));
        layoutEdges.push_back(std::move(le));
    }

    return computeAbstractAutoLayout(layoutNodes, layoutEdges, options);
}

AutoLayoutResult computeGraphAutoLayout(
    const FactoryGraph& graph,
    const FactorySolver* solver,
    const AutoLayoutOptions& options) {
    return computeCanvasAutoLayout(graph, solver, kRootSubgraphId, {}, options);
}
