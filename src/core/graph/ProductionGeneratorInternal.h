#ifndef PRODUCTION_GENERATOR_INTERNAL_H
#define PRODUCTION_GENERATOR_INTERNAL_H

#include "core/graph/ProductionGenerator.h"

#include <absl/time/time.h>

#include <algorithm>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "core/expr/UserMathExpr.h"

namespace generator_detail {

constexpr double kZeroEps = 1e-9;
constexpr double kScaledZeroEps = 1e-12;
constexpr uint32_t kInfDist = std::numeric_limits<uint32_t>::max();

inline bool isCancelled(const std::atomic<bool>* cancelFlag) {
    return cancelFlag != nullptr && cancelFlag->load(std::memory_order_relaxed);
}

inline void sortUnique(std::vector<uint32_t>& vec) {
    std::sort(vec.begin(), vec.end());
    vec.erase(std::unique(vec.begin(), vec.end()), vec.end());
}

inline bool boolOrExprIsUnconditionallyTrue(const gamedata::BoolOrExpr& be) {
    if (!be.is_present) return true;
    if (be.is_literal) return be.literal_value;
    return expr::trimMathExpr(be.expr_src) == "true";
}

// Non-owning lightweight callable wrapper for resource-availability predicates
// (avoids heap allocations in hot BFS / strict-mode loops).
class ResPredRef {
public:
    template <typename Fn>
    ResPredRef(const Fn& fn)
        : m_obj(&fn),
          m_call([](const void* p, uint32_t resIdx) -> bool {
              return (*static_cast<const Fn*>(p))(resIdx);
          }) {}

    bool operator()(uint32_t resIdx) const { return m_call(m_obj, resIdx); }

private:
    const void* m_obj = nullptr;
    bool (*m_call)(const void*, uint32_t) = nullptr;
};

enum class StageFlow : uint8_t {
    Proceed,
    RetryNextWidenTier,
    ReturnEarly
};

enum class RecipeRejectReason : uint8_t {
    Unknown = 0,
    Allowed,
    HiddenByGlobal,
    BlacklistedRecipe,
    NoAllowedMachine,
    FilteredByPicker
};

struct LinearCost {
    std::vector<double> x; // size = numCands (coefficients on scaled x̃_k)
    std::vector<double> u; // size = numConeRes (coefficients on scaled u'_c)
    std::vector<double> s; // size = numConeRes (coefficients on scaled s'_c)

    LinearCost() = default;
    LinearCost(size_t numCands, size_t numConeRes)
        : x(numCands, 0.0), u(numConeRes, 0.0), s(numConeRes, 0.0) {}

    bool empty() const {
        for (double v : x) if (v != 0.0) return false;
        for (double v : u) if (v != 0.0) return false;
        for (double v : s) if (v != 0.0) return false;
        return true;
    }

    double maxAbsCoeff() const {
        double m = 0.0;
        for (double v : x) if (std::isfinite(v)) m = std::max(m, std::abs(v));
        for (double v : u) if (std::isfinite(v)) m = std::max(m, std::abs(v));
        for (double v : s) if (std::isfinite(v)) m = std::max(m, std::abs(v));
        return m;
    }

    void addScaled(const LinearCost& other, double scale) {
        if (scale == 0.0) return;
        for (size_t i = 0; i < x.size() && i < other.x.size(); ++i) x[i] += other.x[i] * scale;
        for (size_t i = 0; i < u.size() && i < other.u.size(); ++i) u[i] += other.u[i] * scale;
        for (size_t i = 0; i < s.size() && i < other.s.size(); ++i) s[i] += other.s[i] * scale;
    }

    double evaluate(
        const std::vector<double>& xScaled,
        const std::vector<double>& uScaled,
        const std::vector<double>& sScaled) const {
        double sum = 0.0;
        for (size_t i = 0; i < x.size() && i < xScaled.size(); ++i) sum += x[i] * xScaled[i];
        for (size_t i = 0; i < u.size() && i < uScaled.size(); ++i) sum += u[i] * uScaled[i];
        for (size_t i = 0; i < s.size() && i < sScaled.size(); ++i) sum += s[i] * sScaled[i];
        return sum;
    }
};

struct CapturedReducedCosts {
    std::vector<double> x;
    std::vector<double> u;
    std::vector<double> s;
    double obj_scale = 1.0;
    bool valid = false;
};

// Compact deterministic sorted vector map replacing std::map<uint32_t, double> on
// EvaluatedCandidate port amounts (typical recipes have 1-8 ports).
struct FlatResAmountMap {
    using value_type = std::pair<uint32_t, double>;
    using iterator = std::vector<value_type>::iterator;
    using const_iterator = std::vector<value_type>::const_iterator;

    std::vector<value_type> entries;

    iterator begin() noexcept { return entries.begin(); }
    iterator end() noexcept { return entries.end(); }
    const_iterator begin() const noexcept { return entries.begin(); }
    const_iterator end() const noexcept { return entries.end(); }
    size_t size() const noexcept { return entries.size(); }
    bool empty() const noexcept { return entries.empty(); }
    void clear() noexcept { entries.clear(); }
    void reserve(size_t n) { entries.reserve(n); }

    iterator find(uint32_t key) noexcept {
        auto it = std::lower_bound(
            entries.begin(), entries.end(), key,
            [](const value_type& p, uint32_t k) { return p.first < k; });
        return (it != entries.end() && it->first == key) ? it : entries.end();
    }

    const_iterator find(uint32_t key) const noexcept {
        auto it = std::lower_bound(
            entries.begin(), entries.end(), key,
            [](const value_type& p, uint32_t k) { return p.first < k; });
        return (it != entries.end() && it->first == key) ? it : entries.end();
    }

    double& operator[](uint32_t key) {
        auto it = std::lower_bound(
            entries.begin(), entries.end(), key,
            [](const value_type& p, uint32_t k) { return p.first < k; });
        if (it != entries.end() && it->first == key) {
            return it->second;
        }
        return entries.emplace(it, key, 0.0)->second;
    }

    const double& at(uint32_t key) const {
        auto it = find(key);
        if (it == entries.end()) {
            throw std::out_of_range("FlatResAmountMap::at");
        }
        return it->second;
    }

    double& at(uint32_t key) {
        auto it = find(key);
        if (it == entries.end()) {
            throw std::out_of_range("FlatResAmountMap::at");
        }
        return it->second;
    }
};

using FlatMetricMap = FlatResAmountMap;

struct EvaluatedCandidate {
    uint32_t recipe_idx = 0;
    uint32_t machine_idx = 0;
    std::string machine_id;
    std::unordered_map<std::string, gamedata::ParamValue> params;
    std::vector<std::pair<uint32_t, expr::FastVal>> fast_params;
    bool params_materialized = false;
    double craft_time_s = 0.0;

    FlatResAmountMap in_amounts;
    FlatResAmountMap out_amounts;

    struct PortEntry {
        std::string slot_key;
        uint32_t res_idx = 0;
        bool is_input = true;
        double amount_per_craft = 0.0;
    };
    std::vector<PortEntry> ports;

    FlatMetricMap metric_per_craft;

    bool is_extractor = false;
    bool is_disposal = false;
    bool is_preferred_machine = false;
    bool is_alternate = false;
    double complexity_weight = 1.0; // Effective Profile/Machine complexity_weight (> 0)
    uint32_t variant_order = 0;     // Monotonic deterministic tie-breaker for Pareto dominance
};

struct ProgressionTierCap {
    std::string global_id;
    std::string attr_name; // e.g. "t" or "tier"
    double cap_value = std::numeric_limits<double>::infinity();
    std::unordered_set<std::string> option_keys;
    bool is_enum_global = false;
};

struct ParamTierCap {
    std::string attr_name;
    double cap_value = std::numeric_limits<double>::infinity();
};

struct ProfileAutoEnumParam {
    std::string param_id;
    uint32_t param_idx = UINT32_MAX;
    int32_t profile_param_slot = -1;
    int32_t option_set_idx = -1;
    const gamedata::ParameterDef* pdef = nullptr;
    const gamedata::OptionSet* oset = nullptr;
    std::optional<ParamTierCap> tier_cap;
    std::vector<std::pair<size_t, std::string>> base_probe_keys; // (original option index, key) passing tier_cap
    std::vector<std::pair<size_t, int32_t>> base_probe_opt_indices; // aligned (origIdx, optIdx)
};

void materializeCandidateParams(
    const gamedata::GamePackage& pkg,
    EvaluatedCandidate& cand);

struct MachineExtraInMeta {
    bool has_extra_ports = false;
    std::vector<uint32_t> fixed_res_indices;                 // All fixed-resource input extra_ports
    std::vector<uint32_t> uncond_fixed_res_indices;          // Unconditionally enabled fixed-resource input extra_ports
    std::vector<std::vector<uint32_t>> uncond_param_groups;  // Unconditionally enabled !allow_none resource_param inputs
};

struct ResolvedTarget {
    uint32_t res_idx = 0;
    std::string res_id;
    double rate_per_s = 0.0;
    std::string single_rate_expr;
    gamedata::RateUnit single_rate_unit = gamedata::RateUnit::PerMinute;
    size_t spec_count = 0;
    GeneratorTargetMode mode = GeneratorTargetMode::Fixed;
};

// Opaque LP runtime state defined solely in ProductionGeneratorLp.cpp so this header stays
// completely free of OR-Tools includes.
struct LpActiveModel;

// Shared helpers defined in ProductionGenerator.cpp
std::string resourceDisplayName(const gamedata::GamePackage& pkg, std::string_view resId);
double toResourceDisplayRate(
    const gamedata::GamePackage& pkg,
    std::string_view resId,
    double canonicalPerS,
    gamedata::RateUnit unit);
std::optional<double> evaluateRateExprToCanonical(
    const gamedata::GamePackage& pkg,
    std::string_view resId,
    std::string_view exprStr,
    gamedata::RateUnit unit);

// Shared helpers defined in ProductionGeneratorEval.cpp
bool checkProportionalCandidateStoich(
    const EvaluatedCandidate& a,
    const EvaluatedCandidate& b,
    double& outAlpha);
std::optional<double> optionNumericAttr(
    const gamedata::OptionSet& oset,
    const gamedata::OptionDef& opt,
    const std::string& attrName);
std::vector<ProgressionTierCap> detectProgressionTierCaps(
    const gamedata::GamePackage& pkg,
    const gamedata::ResolvedGlobals& globals);
std::optional<ParamTierCap> matchParamTierCap(
    const gamedata::ParameterDef& pdef,
    const gamedata::OptionSet* oset,
    const std::vector<ProgressionTierCap>& caps);
bool isAutoTierEnumParamWithCaps(
    const gamedata::GamePackage& pkg,
    const gamedata::ParameterDef& pdef,
    const std::vector<ProgressionTierCap>& caps);

struct GlopRetryHint {
    bool prefer_no_presolve = false;
};

// Shared orchestrator context matching PackageLoader / FactoryNodeEditorInternal patterns.
struct GenerateContext {
    // Immutable inputs
    std::shared_ptr<const gamedata::GamePackage> pkg;
    const GeneratorRequest& req;
    const CatalogIncidenceIndex& index;
    const gamedata::ResolvedGlobals& globals;
    const std::vector<std::string>& preferredMachines;
    const std::unordered_map<std::string, gamedata::ParamValue>* storedGlobals = nullptr;
    const std::atomic<bool>* cancelFlag = nullptr;

    // Output & timing
    GeneratorResult result;
    absl::Time tTotalStart{};
    absl::Time tPruneStart{};
    absl::Time tLpStart{};
    double accumPruneMs = 0.0;
    double accumEvalMs = 0.0;
    double accumLpMs = 0.0;

    // Dimensions & display
    size_t numRes = 0;
    size_t numRec = 0;
    size_t numMach = 0;
    gamedata::RateUnit displayUnit = gamedata::RateUnit::PerMinute;

    // Stage 0 — Validated Request, Targets, Inputs & Blacklist
    std::unordered_map<uint32_t, size_t> targetSlotByRes;
    std::vector<ResolvedTarget> targets;
    std::vector<uint8_t> isTargetRes;
    std::vector<uint8_t> isFixedTargetRes;
    std::vector<uint8_t> isCoProductTargetRes;
    size_t fixedTargetCount = 0;
    bool hasCoProductTargets = false;

    std::vector<uint8_t> blacklistedRecipes;
    std::vector<uint8_t> blacklistedMachines;
    std::unordered_map<std::string, size_t> preferredMachineRank;
    std::vector<const gamedata::Profile*> machineProfilePtr;
    std::vector<uint8_t> machineVisFast; // 0=hidden/blacklisted, 1=always visible, 2=dynamic recipe_visible_if
    std::vector<size_t> machinePrefRank; // SIZE_MAX if not preferred
    std::vector<MachineExtraInMeta> machineExtraInMeta;
    std::vector<RecipeRejectReason> recipeStatusCache;
    std::unordered_map<uint32_t, std::string> recipeFilterBlockLabel;

    std::vector<uint8_t> availInput;
    std::vector<uint8_t> inputUnlimited;
    std::vector<uint8_t> disabledInput;
    std::vector<double> inputCap;
    std::vector<std::optional<double>> inputCustomWeight;
    std::vector<const GeneratorInputSpec*> userInputSpec;
    std::vector<uint8_t> forbidExcessRes;

    // Extra-port override overlay (when default_param_overrides touches extra_ports)
    std::unordered_map<uint32_t, std::vector<CatalogIncidenceIndex::ExtraPortIncidence>> overrideRecipeExtraPorts;
    std::unordered_map<uint32_t, std::vector<uint32_t>> overrideProducersOf;
    std::vector<uint8_t> hasOverrideExtraPorts;
    std::vector<uint8_t> hasOverrideProducers;
    std::vector<uint8_t> overrideRecHasExtraIn;
    std::vector<uint8_t> overrideRecHasExtraOut;
    std::vector<uint8_t> overrideMachOverridden;

    // Precomputed Stage C / Eval metadata
    std::vector<uint8_t> machineHasExtraResourceParam;
    std::vector<ProgressionTierCap> progressionTierCaps;
    std::optional<std::string> balancedPowerMetricId;
    std::vector<std::string> objectiveMetrics;
    std::vector<uint32_t> objectiveMetricIndices;
    std::vector<uint32_t> allLinearMetricIndices;
    std::unordered_map<std::string, std::vector<ProfileAutoEnumParam>> profAutoEnumParams;
    std::unordered_map<std::string, bool> profHasCondPorts;
    std::vector<const std::vector<ProfileAutoEnumParam>*> machineAutoEnumPtr;
    std::vector<uint8_t> machineHasCondPorts;
    std::vector<uint8_t> machineNeedsOverrideUi;
    std::unordered_map<uint64_t, std::vector<std::pair<size_t, std::string>>> machineFilteredAutoEnumKeys;
    std::unordered_map<uint64_t, std::vector<std::pair<size_t, int32_t>>> machineFilteredAutoEnumOptIndices;

    // Stage B persistent state across widening tiers
    std::vector<uint8_t> inBackRes;
    std::vector<uint8_t> inBackRec;
    std::vector<uint32_t> backConeResources;
    std::vector<uint32_t> backConeRecipes;
    bool largeConeMode = false;
    size_t maxWidenTiers = 1;
    size_t widenTier = 0;
    size_t fwdUnreachedTargets = 0;
    std::unordered_map<uint32_t, bool> passiveRegenCache;
    std::vector<uint8_t> seedAllSupplied;
    std::vector<uint8_t> seedExtractableSupplied;
    std::vector<uint8_t> seedUnlimitedSupplied;
    bool hasAnyFiniteInputCap = false;
    bool hasAnyOrphanSeed = false;
    std::vector<uint8_t> excludedLargeConeRecipes;
    size_t totalBlockedEvalPruned = 0;
    bool priorTierFailedInLp = false;
    std::unordered_map<uint32_t, std::vector<EvaluatedCandidate>> stableEvalCache;
    std::vector<uint8_t> recipeCacheable;

    // Active widening-tier cone & Stage C evaluation state
    std::vector<uint32_t> finalConeRecipes;
    std::vector<uint8_t> aliveRec;
    std::vector<uint8_t> producible;
    std::vector<uint8_t> inConeRes;
    std::vector<EvaluatedCandidate> candidates;
    std::unordered_map<uint32_t, std::string> evalBlockMsgs;
    std::vector<uint32_t> evalBlockedRecipesThisTier;
    uint32_t evalCounter = 0;

    // Stage D LP -> Stage 3b/3c MILP handoff state
    std::vector<uint32_t> coneResources;
    std::vector<int32_t> resToConeSlot;
    std::vector<double> demandByCone;
    std::vector<std::vector<size_t>> extractorsByCone;
    std::vector<uint8_t> hasExternalVar;
    std::vector<double> candScale;
    std::vector<double> resScale;
    std::vector<std::vector<std::pair<size_t, double>>> rowNetTerms;
    std::unordered_set<uint32_t> strictPerpetualBanRecs;

    std::vector<double> coProductFloorScaled;
    std::vector<uint8_t> coProductUnboundedCapped;
    std::vector<double> coProductGamma;
    bool hasCoProductCredits = false;
    bool lockFixedTargetExcessZero = false;
    bool coProductHarvestLocked = false;
    double preLockStage1Primary = 0.0;
    bool autoOnlyFailedUnbounded = false;

    LinearCost costRaw;
    LinearCost costMach;
    LinearCost costPower;
    LinearCost costMetric;
    LinearCost costByp;
    LinearCost costPars;
    LinearCost costOrphanRaw;
    LinearCost costPrimary;
    LinearCost costStage1;
    LinearCost costStage2;
    double balancedMachAlpha = 0.03;
    double balancedPowerAlpha = 0.0;
    double balancedPStar = 0.0;
    bool hasCachedBalancedCal = false;
    double cachedRefBalObj = 1.0;
    std::unordered_set<uint32_t> calActiveRecs;

    std::vector<double> candPrefPenalty;
    std::vector<double> candMaxPortAmt;
    std::vector<double> candMachFactor;
    bool isDiscretePrimary = false;
    bool isStrictByproductStage1 = false;
    bool customIncludesByproducts = false;
    bool useOrphanRawGuard = false;
    bool orphanGuardActive = false;
    double orphanMinObj = 0.0;
    std::vector<uint8_t> orphanZeroLocked;
    CapturedReducedCosts rcOrphan;
    CapturedReducedCosts rcStage1;
    CapturedReducedCosts rcStage2;
    double stage1Obj = 0.0;
    double stage1MaxCoeff = 1.0;
    bool stage1UsedRelaxedFeasTol = false;
    int stage1Status = -1; // MPSolver::ResultStatus cast to int (OPTIMAL == 0)
    double stage2Obj = 0.0;
    double unguardedStage2BypVal = 0.0;
    bool stage2Optimal = false;
    bool stage2UsedRelaxedFeasTol = false;
    bool applyAllowWithPenaltyStage2Guard = false;
    double lpBasePrimaryObj = 0.0;

    std::vector<double> xScaledSol;
    std::vector<double> uScaledSol;
    std::vector<double> sScaledSol;

    std::unique_ptr<LpActiveModel> lpModel;
    GlopRetryHint glopRetryHint;

    // Stage 3b/3c -> Stage F physical rates
    std::vector<double> xSol;
    std::vector<double> uSol;
    std::vector<double> sSol;

    // Constructor / destructor defined in ProductionGeneratorLp.cpp (for LpActiveModel complete type)
    GenerateContext(
        std::shared_ptr<const gamedata::GamePackage> inPkg,
        const GeneratorRequest& inReq,
        const CatalogIncidenceIndex& inIndex,
        const gamedata::ResolvedGlobals& inGlobals,
        const std::vector<std::string>& inPreferredMachines,
        const std::unordered_map<std::string, gamedata::ParamValue>* inStoredGlobals,
        const std::atomic<bool>* inCancelFlag);
    ~GenerateContext();
    GenerateContext(const GenerateContext&) = delete;
    GenerateContext& operator=(const GenerateContext&) = delete;

    // Inline accessors
    bool hasExternalSupply(uint32_t resIdx) const {
        return !isCoProductTargetRes[resIdx] &&
               availInput[resIdx] && (inputUnlimited[resIdx] || inputCap[resIdx] > kZeroEps);
    }

    double resourceNormWeight(uint32_t resIdx) const {
        if (!req.weights.normalize_resource_kinds) {
            return 1.0;
        }
        return 1.0 / std::max(1.0, index.resourceUnitScale(resIdx));
    }

    bool isOrphanNonExtractableRaw(uint32_t resIdx) const {
        if (!req.auto_raw_inputs) return false;
        if (!index.packHasExtractors()) return false;
        if (!index.isNaturalRaw(resIdx)) return false;
        if (index.isExplicitRaw(resIdx)) return false;
        if (!index.extractorsOf(resIdx).empty()) return false;
        if (inputCustomWeight[resIdx].has_value()) return false;
        if (userInputSpec[resIdx] != nullptr && userInputSpec[resIdx]->enabled &&
            !userInputSpec[resIdx]->auto_added_raw) {
            return false;
        }
        return true;
    }

    bool isExcessForbiddenForRes(uint32_t resIdx) const {
        return (req.byproduct_policy == GeneratorByproductPolicy::ForbidExcess) ||
               (resIdx < forbidExcessRes.size() && forbidExcessRes[resIdx] != 0);
    }

    const std::vector<CatalogIncidenceIndex::ExtraPortIncidence>& getRecipeExtraPorts(uint32_t rIdx) const {
        if (!hasOverrideExtraPorts.empty() && hasOverrideExtraPorts[rIdx]) {
            return overrideRecipeExtraPorts.at(rIdx);
        }
        return index.m_recipeExtraPorts[rIdx];
    }

    const std::vector<uint32_t>& getProducersOf(uint32_t resIdx) const {
        if (!hasOverrideProducers.empty() && hasOverrideProducers[resIdx]) {
            return overrideProducersOf.at(resIdx);
        }
        return index.m_producersOf[resIdx];
    }

    bool recipeHasAnyExtraIn(uint32_t rIdx) const {
        if (!hasOverrideExtraPorts.empty() && hasOverrideExtraPorts[rIdx]) {
            return overrideRecHasExtraIn[rIdx] != 0;
        }
        return index.m_recipeHasAnyExtraInput[rIdx] != 0;
    }

    bool recipeHasAnyExtraOut(uint32_t rIdx) const {
        if (!hasOverrideExtraPorts.empty() && hasOverrideExtraPorts[rIdx]) {
            return overrideRecHasExtraOut[rIdx] != 0;
        }
        return index.m_recipeHasAnyExtraOutput[rIdx] != 0;
    }

    bool isMachineAllowedAndVisible(uint32_t mIdx, uint32_t rIdx) const;

    std::span<const uint32_t> recipeOutputsSpan(uint32_t rIdx, std::vector<uint32_t>& scratch) const {
        if (!recipeHasAnyExtraOut(rIdx)) {
            return index.m_recipeStaticOutputs[rIdx];
        }
        recipeOutputsForCone(rIdx, scratch);
        return scratch;
    }

    const LinearCost& relaxedPrimaryCost() const {
        return isStrictByproductStage1 ? costPrimary : costStage1;
    }

    // ProductionGenerator.cpp
    void finalizeTiming();

    // ProductionGeneratorCone.cpp
    struct ForwardBfsResult {
        std::vector<uint32_t> resDist;
        std::vector<uint32_t> recMaxInDist;
        std::vector<uint8_t> recReachable;
        uint32_t maxTargetDist = 0;
        size_t unreachedTargets = 0;
        bool cancelled = false;
    };
    bool isRecipeAllowedConst(uint32_t rIdx) const;
    bool recipeHasBootstrapInputForStrict(uint32_t rIdx) const;
    void staticPortInOutAmt(uint32_t rIdx, uint32_t resIdx, double& inAmt, double& outAmt) const;
    bool strictNeedsSeedForNetPosSelfLoop(uint32_t rIdx) const;
    bool isPassiveZeroEnergyRegenerator(
        uint32_t rIdx,
        const std::optional<std::string>& powerMetricIdForStrict);
    ForwardBfsResult runForwardReachabilityBfs(
        const std::vector<uint8_t>& seedSupplied,
        const std::vector<uint8_t>* excludedRecs,
        uint32_t depthSlack,
        bool recordTrace,
        const std::optional<std::string>& powerMetricIdForStrict);
    bool validateAndResolveRequest();
    RecipeRejectReason checkRecipeEligibility(uint32_t rIdx);
    bool isRecipeAllowed(uint32_t rIdx);
    bool hasAllowedZeroInputExtractorMachine(uint32_t rIdx) const;
    bool isExtractorAllowedFor(uint32_t rIdx, uint32_t resIdx);
    bool isBlockedStrictWorldExtractor(uint32_t rIdx) const;
    bool allMachinesBlockedByExtraInputsPred(
        uint32_t rIdx,
        ResPredRef resAvailFn,
        std::vector<uint32_t>* outMissingExtra = nullptr,
        bool ignoreRateInvariant = false) const;
    void recipeOutputsForCone(uint32_t rIdx, std::vector<uint32_t>& outResList) const;
    bool runInitialBackwardBfs();
    StageFlow runWideningConePass();
    GeneratorInfeasibilityReport buildTier1StructuralDiagnostics(
        const std::vector<uint32_t>& unreachableTargets,
        const std::unordered_map<uint32_t, std::string>* evalBlockMsgs);

    // ProductionGeneratorEval.cpp
    void buildExtraPortOverlay();
    void initEvalMetadata();
    void stashStableEvalCacheForRetry();
    void evaluateRecipesBatch(const std::vector<uint32_t>& batch);
    StageFlow runStageCEvaluation();

    // ProductionGeneratorLp.cpp
    double inputCostWeight(uint32_t resIdx, bool applyPriority = true) const;
    double worldExtractorOutputWeight(uint32_t resIdx, bool applyPriority = true) const;
    std::pair<double, double> sBoundsForSlot(size_t c, bool enforceCoProdFloor) const;
    double maxMassBalanceRelResidual(
        const std::vector<double>& xs,
        const std::vector<double>& us,
        const std::vector<double>& ss) const;
    void buildAndSolveStageD1(bool reuseBalancedCal = false);
    void eliminateStrictUngroundedCycles();
    StageFlow runStageD1AndEnrichment();
    bool runStageD23AndInfeasibility();

    // ProductionGeneratorMilp.cpp
    bool runStage3bMilpAndPolish();
    void runStage3cRightSizingAndCleanups();

    // ProductionGeneratorSynth.cpp
    bool runStageFSynthesizeAndLayout();
};

} // namespace generator_detail

#endif // PRODUCTION_GENERATOR_INTERNAL_H