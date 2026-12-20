#ifndef GAME_DATA_LOADER_INTERNAL_H
#define GAME_DATA_LOADER_INTERNAL_H

#include "core/data/GameDataLoader.h"
#include "core/expr/ExprCompiler.h"
#include "core/expr/ExprDiagnostic.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace gamedata::loader_detail {

using json = nlohmann::ordered_json;

std::string formatDoubleLiteral(double d);
void addUnique(std::vector<std::string>& vec, const std::string& item);
std::string jsonTypeName(const json& j);
bool isBuiltinEntityField(std::string_view entity_kind, std::string_view attr_name);
bool isSuitableWidgetForType(ParameterType type, UiWidget widget);
std::optional<UiWidget> parseUiWidget(std::string_view s);

struct DuplicateKeyInfo {
    std::string json_pointer;
    std::string key;
};

struct RawEntry {
    std::string file;
    std::string json_pointer;
    json value;
};

struct RawArrayItem {
    std::string file;
    std::string json_pointer;
    size_t index_in_file = 0;
    json value;
};

struct ExpressionCacheKey {
    std::string profile_id;
    expr::ExprContext context = expr::ExprContext::PreSolveLet;
    expr::ExpectedType expected_type = expr::ExpectedType::Number;
    bool port_has_base_resource = true;
    std::string source;

    bool operator==(const ExpressionCacheKey& other) const {
        return profile_id == other.profile_id &&
               context == other.context &&
               expected_type == other.expected_type &&
               port_has_base_resource == other.port_has_base_resource &&
               source == other.source;
    }
};

struct ExpressionCacheKeyHash {
    size_t operator()(const ExpressionCacheKey& k) const noexcept {
        size_t h1 = std::hash<std::string>{}(k.profile_id);
        size_t h2 = std::hash<int>{}(static_cast<int>(k.context));
        size_t h3 = std::hash<int>{}(static_cast<int>(k.expected_type));
        size_t h4 = std::hash<bool>{}(k.port_has_base_resource);
        size_t h5 = std::hash<std::string>{}(k.source);
        return h1 ^ (h2 << 1) ^ (h3 << 2) ^ (h4 << 3) ^ (h5 << 4);
    }
};

class PackageLoader {
public:
    PackageLoader(
        const std::filesystem::path& package_root,
        const std::unordered_map<std::string, std::string>* virtual_shards,
        GamePackage& out_pkg,
        LoadReport& out_report,
        const LoadOptions& options)
        : m_packageRoot(package_root),
          m_virtualShards(virtual_shards),
          m_pkg(out_pkg),
          m_report(out_report),
          m_skipRecipes(options.skip_recipes),
          m_cancelFlag(options.cancel_flag),
          m_progressCb(options.progress_cb) {}

    bool loadFromManifestText(std::string_view manifest_text, const std::string& manifest_rel_name);

    void addFatal(
        std::string rule_id,
        std::string file,
        std::string json_pointer,
        std::string message,
        size_t line = 0,
        size_t col = 0,
        std::string subject = {});

private:
    struct EntityScope {
        std::string& slot;
        std::string prev;
        EntityScope(std::string& s, std::string val) : slot(s), prev(std::move(s)) {
            slot = std::move(val);
        }
        ~EntityScope() { slot = std::move(prev); }
    };

    struct LazyEntityScope {
        std::string_view& prefix_slot;
        std::string_view& id_slot;
        std::string_view prev_prefix;
        std::string_view prev_id;
        LazyEntityScope(std::string_view& ps, std::string_view& is,
                        std::string_view p, std::string_view id)
            : prefix_slot(ps), id_slot(is), prev_prefix(ps), prev_id(is) {
            prefix_slot = p;
            id_slot = id;
        }
        ~LazyEntityScope() {
            prefix_slot = prev_prefix;
            id_slot = prev_id;
        }
    };

    struct PendingShard {
        std::string rel_name;
        std::filesystem::path full_path;
        const std::string* virtual_text = nullptr;
    };

    struct PendingParam {
        std::string id;
        RawEntry raw;
        ParameterDef def;
    };

    // Core diagnostics & cascade tracking (GameDataLoader.cpp)
    std::string currentEntityString() const;
    static void setCause(std::string& out_cause, std::string cause);
    size_t recordLoadedFile(const std::string& rel_path, uint64_t bytes);
    void incrementFileRecipes(const std::string& rel_path);
    std::string resolveDropRoot(const std::string& entity_key) const;
    void recordCascadeDrop(
        const std::string& singular_kind,
        const std::string& id,
        const std::string& cause_key);
    static std::string compileErrorSubject(const expr::CompileError& cerr);
    static std::string formatDiagnostic(const LoadDiagnostic& d);
    void addError(
        std::string rule_id,
        std::string file,
        std::string json_pointer,
        std::string message,
        size_t line = 0,
        size_t col = 0,
        std::string subject = {});
    void addCompileError(
        const expr::CompileError& cerr,
        std::string file,
        std::string json_pointer,
        std::string override_rule_id = {},
        std::string suffix_msg = {});
    void addWarning(
        std::string rule_id,
        std::string file,
        std::string json_pointer,
        std::string message,
        std::string subject = {},
        std::string_view waiver_target = {});
    void markDropped(const std::string& kind, const std::string& id);
    std::string formatUnknownFieldMessage(
        std::string_view key,
        std::span<const std::string> allowed_keys);
    bool checkAllowedKeys(
        const json& obj,
        const std::string& file,
        const std::string& base_ptr,
        std::span<const std::string> allowed_keys);
    std::optional<std::string> findSecondaryCompileCause(const expr::CompileError& err) const;
    std::optional<std::string> findFailedEntityCause(const expr::CompiledExpr& comp) const;
    void recordExprUsage(const expr::CompiledExpr& comp, bool in_resource_expr = false);

    // Stage 0: Manifest & Shard Loading (GameDataLoader.cpp)
    static bool pathEscapesRoot(const std::filesystem::path& rel_path);
    static bool iconRootEscapesGameDir(const std::filesystem::path& rel_path);
    void processDuplicateKeysFromSax(
        const std::string& file,
        const std::vector<DuplicateKeyInfo>& dup_keys);
    bool collectTopLevelSections(
        const json& root,
        const std::string& file,
        bool is_manifest);
    bool runStage0(std::string_view manifest_text, const std::string& manifest_rel_name);
    void collectPendingShardsForInclude(
        const std::string& raw_inc,
        const std::filesystem::path& rel_inc,
        const std::string& inc_ptr,
        const std::string& manifest_rel_name,
        std::unordered_set<std::string>& seen_shard_paths,
        std::vector<PendingShard>& out_pending);
    void loadSingleShardFile(const std::string& rel_name, const std::filesystem::path& full_path);
    void loadSingleShardText(const std::string& rel_name, std::string_view text);

    // Stages 1-5: Schema & Core Entities (GameDataLoaderEntities.cpp)
    void runStage1();
    bool validateAttributeDeclaration(
        std::string_view entity_kind,
        const std::string& attr_name,
        const json& j,
        const std::string& file,
        const std::string& ptr,
        AttributeDecl& out_decl);
    bool parseTypedAttrValue(
        expr::AttrType expected_type,
        const json& val,
        const std::string& file,
        const std::string& ptr,
        expr::EvalValue& out_val);
    bool validateEntityAttrs(
        const std::string& entity_kind,
        const std::string& decl_path_prefix,
        const std::unordered_map<std::string, AttributeDecl>& declared_attrs,
        const std::unordered_set<std::string>& failed_attrs_for_kind,
        const json& attrs_json,
        const std::string& file,
        const std::string& ptr,
        std::unordered_map<std::string, expr::EvalValue>& out_attrs,
        std::string& out_cascade_root);
    void runStage2();
    void runStage3();
    bool validateParamStructure(
        const std::string& id,
        const RawEntry& raw,
        bool is_global,
        ParameterDef& out_def,
        std::string& out_cascade_root);
    static expr::ParamCompileInfo makeParamCompileInfo(const ParameterDef& def);
    expr::CompileEnv buildBaseCompileEnv();
    bool compileParamStaticExprs(
        ParameterDef& def,
        const RawEntry& raw,
        bool is_global,
        const expr::CompileEnv& base_env,
        std::vector<std::string>& out_referenced_globals,
        std::vector<std::string>& out_referenced_params,
        std::string& out_cascade_root);
    void runStage4();
    void runStage5();

    // Stage 6: Profiles (GameDataLoaderProfiles.cpp)
    bool compileProfileMetricEntry(
        const std::string& metric_id,
        const json& entry_j,
        const std::string& file,
        const std::string& ptr,
        const expr::CompileEnv& base_env,
        ProfileMetricEntry& out_entry,
        std::string& out_cascade_root);
    static Profile makeBuiltinDefaultProfile();
    void runStage6();
    static bool isDisplayableScalarType(const expr::ExprType& t);
    bool validateIconEnumParamRef(
        const std::string& param_id,
        const std::vector<std::string>& prof_params,
        const std::string& prof_id,
        const std::string& file,
        const std::string& ptr,
        std::string& out_cascade_root);
    bool compileIconBadgeVisibleIf(
        const json& parent_obj,
        const expr::CompileEnv* prof_env,
        const std::string& file,
        const std::string& ptr,
        BoolOrExpr& out_be,
        std::string& out_cascade_root);
    bool parseAndValidateIconParamAndBadge(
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
        std::string& out_cascade_root);
    bool recompileInheritedIconBadges(
        Profile& prof,
        const expr::CompileEnv& prof_env,
        const std::string& file,
        const std::string& base_ptr,
        std::string& out_cascade_root);
    bool compileNodeViewDisplayExpr(
        const std::string& src,
        const expr::CompileEnv& prof_env,
        const std::string& file,
        const std::string& ptr,
        expr::CompiledExpr& out_compiled,
        std::string& out_cascade_root);
    bool compileNodeViewVisibleIf(
        const json& parent_obj,
        const expr::CompileEnv& prof_env,
        const std::string& file,
        const std::string& ptr,
        BoolOrExpr& out_be,
        std::string& out_cascade_root);
    bool parseAndCompileNodeView(
        Profile& prof,
        const json& nv_j,
        const expr::CompileEnv& prof_env,
        const std::string& file,
        const std::string& nv_ptr,
        std::string& out_cascade_root);
    bool recompileInheritedNodeView(
        Profile& prof,
        const expr::CompileEnv& prof_env,
        const std::string& file,
        const std::string& nv_ptr,
        std::string& out_cascade_root,
        bool recompile_badges = true,
        bool recompile_rows = true);
    bool parseAndCompileVisibilityField(
        const json& parent_obj,
        const char* field,
        expr::ExprContext context,
        const expr::CompileEnv& base_env,
        const std::string& file,
        const std::string& base_ptr,
        BoolOrExpr& in_out_be,
        std::string& out_cascade_root);
    bool mergeAndCompileProfile(
        Profile& prof,
        const RawEntry& raw,
        const expr::CompileEnv& base_env,
        std::string& out_cascade_root);

    // Stages 7-8: Machines & Recipes (GameDataLoaderRecipes.cpp)
    void runStage7();
    expr::CompileResult compileCachedWithProfile(
        const Profile& prof,
        const expr::CompileEnv& base_env,
        expr::ExprContext context,
        expr::ExpectedType expected_type,
        bool port_has_base_resource,
        const std::string& source,
        bool allow_cache);
    bool parseRecipePortList(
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
        std::string& out_cascade_root);
    bool validateAndCompileRecipeForProfile(
        Recipe& rec,
        const Profile& prof,
        const std::string& rep_machine_id,
        const std::string& file,
        const std::string& rec_ptr,
        const expr::CompileEnv& base_env,
        const std::unordered_set<std::string>& rec_resource_params,
        CompiledRecipeProfile& out_compiled,
        std::unordered_set<std::string>& out_formula_params,
        std::string& out_cascade_root);
    void runStage8();

    // Stages 8b-8c: UI Configuration (GameDataLoaderUi.cpp)
    void runStage8bRecipePicker();
    void runStage8cTotalsAndPanels();

    // Stage 9: Unused Warnings & Base EvalEnv (GameDataLoader.cpp)
    void runStage9();

    bool checkCancelled() {
        if (m_cancelFlag != nullptr && m_cancelFlag->load(std::memory_order_relaxed)) {
            m_report.cancelled = true;
            return true;
        }
        return false;
    }

    void reportProgress(std::string stage, float fraction) const {
        if (m_progressCb) {
            m_progressCb(LoadProgress{std::move(stage), fraction});
        }
    }

    std::filesystem::path m_packageRoot;
    const std::unordered_map<std::string, std::string>* m_virtualShards = nullptr;
    GamePackage& m_pkg;
    LoadReport& m_report;
    expr::SuggestionBudget m_suggestionBudget;

    json m_manifestJson;

    // Raw collected entries in deterministic file order
    std::vector<std::string> m_resourceKindOrder;
    std::unordered_map<std::string, RawEntry> m_rawResourceKinds;

    std::unordered_map<std::string, std::vector<std::string>> m_attributeOrder;
    std::unordered_map<std::string, std::unordered_map<std::string, RawEntry>> m_rawAttributes;

    std::vector<std::string> m_tableOrder;
    std::unordered_map<std::string, RawEntry> m_rawTables;

    std::vector<std::string> m_optionSetOrder;
    std::unordered_map<std::string, RawEntry> m_rawOptionSets;

    std::vector<std::string> m_parameterOrder;
    std::unordered_map<std::string, RawEntry> m_rawParameters;

    std::vector<std::string> m_globalOrder;
    std::unordered_map<std::string, RawEntry> m_rawGlobals;

    std::vector<std::string> m_metricOrder;
    std::unordered_map<std::string, RawEntry> m_rawMetrics;

    std::vector<std::string> m_profileOrder;
    std::unordered_map<std::string, RawEntry> m_rawProfiles;

    std::vector<std::string> m_idAliasOrder;
    std::unordered_map<std::string, RawEntry> m_rawIdAliases;

    std::vector<RawArrayItem> m_rawResources;
    std::vector<RawArrayItem> m_rawUiIcons;
    std::vector<RawArrayItem> m_rawMachines;
    std::vector<RawArrayItem> m_rawRecipes;
    std::vector<RawArrayItem> m_rawWaivers;
    std::vector<RawEntry> m_rawRecipePickers;
    bool m_hasRawTotalsSections = false;
    std::vector<RawArrayItem> m_rawTotalsSections;
    std::vector<RawArrayItem> m_rawPanels;

    // Failed entity sets for secondary error suppression (§9.1)
    std::unordered_set<std::string> m_failedResourceKinds;
    std::unordered_map<std::string, std::unordered_set<std::string>> m_failedAttrs;
    std::unordered_set<std::string> m_failedResources;
    std::unordered_set<std::string> m_tagsOfFailedResources;
    std::unordered_map<std::string, std::string> m_failedTagCause;
    std::unordered_set<std::string> m_failedOptionSets;
    std::unordered_set<std::string> m_failedTables;
    std::unordered_set<std::string> m_failedParameters;
    std::unordered_set<std::string> m_failedGlobals;
    std::unordered_set<std::string> m_failedMetrics;
    std::unordered_set<std::string> m_failedProfiles;
    std::unordered_set<std::string> m_failedMachines;
    std::unordered_set<std::string> m_categoriesOfFailedMachines;
    std::unordered_map<std::string, std::string> m_failedCategoryCause;
    std::unordered_set<std::string> m_failedRecipes;

    std::string m_currentEntity;
    std::string_view m_currentEntityPrefix;
    std::string_view m_currentEntityId;
    std::unordered_map<std::string, size_t> m_loadedFileIndex;

    // Usage sets for V-W-2 single-pass marking (§2.9 item 5)
    std::unordered_set<std::string> m_usedParameters;
    std::unordered_set<std::string> m_usedOptionSets;
    std::unordered_set<std::string> m_usedTables;
    std::unordered_set<std::string> m_usedMetrics;
    std::unordered_set<std::string> m_usedMachines;
    std::unordered_set<std::string> m_usedResources;
    std::vector<uint8_t> m_machineUsedFlags;
    std::vector<uint8_t> m_resourceUsedFlags;

    std::unordered_set<std::string> m_resourceAttrsUsedInResourceExpr;
    std::unordered_set<std::string> m_machineAttrsUsedInResourceExpr;
    std::unordered_set<std::string> m_recipeAttrsUsedInResourceExpr;
    std::unordered_set<std::string> m_portAttrsUsedInResourceExpr;

    // Compiled expression cache (§2.9 item 2)
    std::unordered_map<ExpressionCacheKey, expr::CompileResult, ExpressionCacheKeyHash> m_exprCache;
    bool m_skipRecipes = false;
    const std::atomic<bool>* m_cancelFlag = nullptr;
    std::function<void(const LoadProgress&)> m_progressCb;
};

} // namespace gamedata::loader_detail

#endif // GAME_DATA_LOADER_INTERNAL_H
