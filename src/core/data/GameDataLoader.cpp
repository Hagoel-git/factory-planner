#include "core/data/GameDataLoader.h"

#include "core/expr/ExprCompiler.h"
#include "core/expr/ExprDiagnostic.h"

#include <absl/log/log.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <fstream>
#include <functional>
#include <iomanip>
#include <limits>
#include <set>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace gamedata {

namespace {

using json = nlohmann::ordered_json;

std::string formatDoubleLiteral(double d) {
    d = expr::normalizeZero(d);
    char buf[64];
    auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), d);
    if (ec == std::errc()) {
        return std::string(buf, ptr);
    }
    std::ostringstream oss;
    oss << std::setprecision(std::numeric_limits<double>::max_digits10) << d;
    return oss.str();
}

void addUnique(std::vector<std::string>& vec, const std::string& item) {
    if (std::find(vec.begin(), vec.end(), item) == vec.end()) {
        vec.push_back(item);
    }
}

std::string jsonTypeName(const json& j) {
    if (j.is_null()) return "null";
    if (j.is_boolean()) return "bool";
    if (j.is_number()) return "number";
    if (j.is_string()) return "string";
    if (j.is_array()) return "array";
    if (j.is_object()) return "object";
    return "unknown";
}

// ============================================================================
// Lazy JSON Pointer Stack (§2.9 item 3)
// ============================================================================

class JsonPathStack {
public:
    void pushKey(std::string_view key) {
        m_frames.push_back(Frame{false, std::string(key), 0});
    }

    void pushIndex(size_t idx) {
        m_frames.push_back(Frame{true, {}, idx});
    }

    void pop() {
        if (!m_frames.empty()) {
            m_frames.pop_back();
        }
    }

    std::string toString() const {
        if (m_frames.empty()) {
            return "/";
        }
        std::string out;
        for (const auto& f : m_frames) {
            out.push_back('/');
            if (f.is_index) {
                out += std::to_string(f.index);
            } else {
                for (char c : f.key) {
                    if (c == '~') {
                        out += "~0";
                    } else if (c == '/') {
                        out += "~1";
                    } else {
                        out.push_back(c);
                    }
                }
            }
        }
        return out;
    }

    std::string toStringWithChild(std::string_view child_key) const {
        std::string base = m_frames.empty() ? "" : toString();
        base.push_back('/');
        for (char c : child_key) {
            if (c == '~') {
                base += "~0";
            } else if (c == '/') {
                base += "~1";
            } else {
                base.push_back(c);
            }
        }
        return base;
    }

    std::string toStringWithIndex(size_t idx) const {
        std::string base = m_frames.empty() ? "" : toString();
        base.push_back('/');
        base += std::to_string(idx);
        return base;
    }

private:
    struct Frame {
        bool is_index = false;
        std::string key;
        size_t index = 0;
    };
    std::vector<Frame> m_frames;
};

struct PathKeyScope {
    JsonPathStack& stack;
    PathKeyScope(JsonPathStack& s, std::string_view key) : stack(s) { stack.pushKey(key); }
    ~PathKeyScope() { stack.pop(); }
};

struct PathIndexScope {
    JsonPathStack& stack;
    PathIndexScope(JsonPathStack& s, size_t idx) : stack(s) { stack.pushIndex(idx); }
    ~PathIndexScope() { stack.pop(); }
};

// ============================================================================
// SAX Parser with In-Object Duplicate Key Filtering (V-ID-2, F-2, V-INC-2)
// ============================================================================

struct DuplicateKeyInfo {
    std::string json_pointer;
    std::string key;
};

struct SaxParseOutcome {
    bool ok = true;
    json root;
    size_t error_line = 1;
    size_t error_col = 1;
    std::string error_message;
    std::vector<DuplicateKeyInfo> duplicate_keys;
};

void computeLineColFromByteOffset(
    std::string_view text,
    size_t one_based_byte_pos,
    size_t& out_line,
    size_t& out_col) {
    out_line = 1;
    out_col = 1;
    size_t target = (one_based_byte_pos > 0) ? (one_based_byte_pos - 1) : 0;
    if (target > text.size()) {
        target = text.size();
    }
    for (size_t i = 0; i < target; ++i) {
        if (text[i] == '\n') {
            ++out_line;
            out_col = 1;
        } else {
            ++out_col;
        }
    }
}

std::string cleanNlohmannParseErrorMessage(std::string_view raw_what) {
    // Strip "[json.exception.parse_error.101] parse error at line X, column Y: "
    size_t colon = raw_what.find(": ");
    if (colon != std::string_view::npos) {
        return std::string(raw_what.substr(colon + 2));
    }
    return std::string(raw_what);
}

class DomWithDuplicateKeySax : public nlohmann::json_sax<json> {
public:
    explicit DomWithDuplicateKeySax(
        std::string_view src,
        SaxParseOutcome& out,
        bool skip_top_level_recipes = false)
        : m_src(src),
          m_out(out),
          m_skip_top_level_recipes(skip_top_level_recipes) {}

    bool null() override {
        if (m_skip_depth > 0) return true;
        if (m_skip_next_value) { m_skip_next_value = false; return true; }
        return acceptPrimitive(json(nullptr));
    }
    bool boolean(bool val) override {
        if (m_skip_depth > 0) return true;
        if (m_skip_next_value) { m_skip_next_value = false; return true; }
        return acceptPrimitive(json(val));
    }
    bool number_integer(number_integer_t val) override {
        if (m_skip_depth > 0) return true;
        if (m_skip_next_value) { m_skip_next_value = false; return true; }
        return acceptPrimitive(json(val));
    }
    bool number_unsigned(number_unsigned_t val) override {
        if (m_skip_depth > 0) return true;
        if (m_skip_next_value) { m_skip_next_value = false; return true; }
        return acceptPrimitive(json(val));
    }
    bool number_float(number_float_t val, const string_t& /*s*/) override {
        if (m_skip_depth > 0) return true;
        if (m_skip_next_value) { m_skip_next_value = false; return true; }
        return acceptPrimitive(json(val));
    }
    bool string(string_t& val) override {
        if (m_skip_depth > 0) return true;
        if (m_skip_next_value) { m_skip_next_value = false; return true; }
        return acceptPrimitive(json(std::move(val)));
    }
    bool binary(binary_t& val) override {
        if (m_skip_depth > 0) return true;
        if (m_skip_next_value) { m_skip_next_value = false; return true; }
        return acceptPrimitive(json(val));
    }

    bool start_object(std::size_t /*elements*/) override {
        if (m_skip_depth > 0) {
            ++m_skip_depth;
            return true;
        }
        if (m_skip_next_value) {
            m_skip_next_value = false;
            m_skip_depth = 1;
            return true;
        }
        json* target = attachContainer(json::object());
        m_stack.push_back(ContainerFrame{true, target, {}, {}, 0});
        return true;
    }

    bool key(string_t& val) override {
        if (m_skip_depth > 0) {
            return true;
        }
        if (m_stack.empty() || !m_stack.back().is_object) {
            return false;
        }
        auto& top = m_stack.back();
        top.current_key = val;
        auto [_, inserted] = top.seen_keys.insert(val);
        if (!inserted) {
            m_out.duplicate_keys.push_back(DuplicateKeyInfo{formatCurrentPointer(val), val});
            m_skip_next_value = true;
            return true;
        }
        if (m_skip_top_level_recipes && m_stack.size() == 1 && val == "recipes") {
            m_skip_next_value = true;
            return true;
        }
        m_object_element = &((*top.node)[val]);
        return true;
    }

    bool end_object() override {
        if (m_skip_depth > 0) {
            --m_skip_depth;
            return true;
        }
        if (!m_stack.empty()) {
            m_stack.pop_back();
        }
        if (!m_stack.empty() && !m_stack.back().is_object) {
            ++m_stack.back().next_array_index;
        }
        return true;
    }

    bool start_array(std::size_t /*elements*/) override {
        if (m_skip_depth > 0) {
            ++m_skip_depth;
            return true;
        }
        if (m_skip_next_value) {
            m_skip_next_value = false;
            m_skip_depth = 1;
            return true;
        }
        json* target = attachContainer(json::array());
        m_stack.push_back(ContainerFrame{false, target, {}, {}, 0});
        return true;
    }

    bool end_array() override {
        if (m_skip_depth > 0) {
            --m_skip_depth;
            return true;
        }
        if (!m_stack.empty()) {
            m_stack.pop_back();
        }
        if (!m_stack.empty() && !m_stack.back().is_object) {
            ++m_stack.back().next_array_index;
        }
        return true;
    }

    bool parse_error(
        std::size_t position,
        const std::string& /*last_token*/,
        const json::exception& ex) override {
        m_out.ok = false;
        computeLineColFromByteOffset(m_src, position, m_out.error_line, m_out.error_col);
        m_out.error_message = cleanNlohmannParseErrorMessage(ex.what());
        return false;
    }

private:
    struct ContainerFrame {
        bool is_object = true;
        json* node = nullptr;
        std::unordered_set<std::string> seen_keys;
        std::string current_key;
        size_t next_array_index = 0;
    };

    bool acceptPrimitive(json&& val) {
        if (m_skip_depth > 0) {
            return true;
        }
        if (m_skip_next_value) {
            m_skip_next_value = false;
            return true;
        }
        if (m_stack.empty()) {
            m_out.root = std::move(val);
            return true;
        }
        auto& top = m_stack.back();
        if (top.is_object) {
            if (m_object_element != nullptr) {
                *m_object_element = std::move(val);
            }
        } else {
            top.node->push_back(std::move(val));
            ++top.next_array_index;
        }
        return true;
    }

    json* attachContainer(json&& container) {
        if (m_stack.empty()) {
            m_out.root = std::move(container);
            return &m_out.root;
        }
        auto& top = m_stack.back();
        if (top.is_object) {
            *m_object_element = std::move(container);
            return m_object_element;
        }
        top.node->push_back(std::move(container));
        return &top.node->back();
    }

    std::string formatCurrentPointer(std::string_view leaf_key) const {
        std::string ptr;
        for (size_t i = 0; i < m_stack.size(); ++i) {
            const auto& f = m_stack[i];
            if (i + 1 < m_stack.size()) {
                ptr.push_back('/');
                if (f.is_object) {
                    ptr += f.current_key;
                } else {
                    ptr += std::to_string(f.next_array_index);
                }
            }
        }
        ptr.push_back('/');
        ptr += leaf_key;
        return ptr;
    }

    std::string_view m_src;
    SaxParseOutcome& m_out;
    std::vector<ContainerFrame> m_stack;
    json* m_object_element = nullptr;
    size_t m_skip_depth = 0;
    bool m_skip_next_value = false;
    bool m_skip_top_level_recipes = false;
};

// Fast zero-allocation JSON scanner that replaces top-level `"recipes": [ ... ]`
// values with `[]` while preserving all other top-level sections verbatim.
// Returns true iff `outFiltered` contains a valid rewritten JSON buffer; returns false
// on non-object or malformed syntax (falling back to full SAX for exact diagnostics)
// or when `"recipes"` is not present at all (zero copy).
bool stripTopLevelRecipesValue(std::string_view src, std::string& outFiltered) {
    if (src.find("\"recipes\"") == std::string_view::npos) {
        return false;
    }
    const char* p = src.data();
    const char* end = p + src.size();

    // Skip optional UTF-8 BOM
    if (end - p >= 3 &&
        static_cast<unsigned char>(p[0]) == 0xEF &&
        static_cast<unsigned char>(p[1]) == 0xBB &&
        static_cast<unsigned char>(p[2]) == 0xBF) {
        p += 3;
    }

    auto skipWs = [&]() {
        while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) {
            ++p;
        }
    };
    auto scanString = [&]() -> bool {
        if (p >= end || *p != '"') return false;
        ++p;
        while (p < end) {
            const char c = *p++;
            if (c == '"') return true;
            if (c == '\\') {
                if (p >= end) return false;
                ++p;
            }
        }
        return false;
    };
    auto scanValue = [&]() -> bool {
        if (p >= end) return false;
        if (*p == '"') {
            return scanString();
        }
        if (*p == '{' || *p == '[') {
            size_t depth = 1;
            ++p;
            while (p < end && depth > 0) {
                const char c = *p;
                if (c == '"') {
                    if (!scanString()) return false;
                    continue;
                }
                if (c == '{' || c == '[') {
                    ++depth;
                } else if (c == '}' || c == ']') {
                    --depth;
                }
                ++p;
            }
            return depth == 0;
        }
        // Primitive token (number, true, false, null)
        const char* start = p;
        while (p < end && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n' &&
               *p != ',' && *p != '}' && *p != ']') {
            ++p;
        }
        return p > start;
    };

    skipWs();
    if (p >= end || *p != '{') {
        return false;
    }

    outFiltered.clear();
    outFiltered.push_back('{');
    ++p;

    bool strippedAny = false;
    bool first = true;
    while (true) {
        skipWs();
        if (p >= end) return false;
        if (*p == '}') {
            outFiltered.push_back('}');
            ++p;
            skipWs();
            return p == end && strippedAny;
        }
        if (!first) {
            if (*p != ',') return false;
            outFiltered.push_back(',');
            ++p;
            skipWs();
        }
        first = false;

        const char* keyStart = p;
        if (!scanString()) return false;
        const char* keyEnd = p;
        const std::string_view keyToken(keyStart, static_cast<size_t>(keyEnd - keyStart));

        skipWs();
        if (p >= end || *p != ':') return false;
        ++p;
        skipWs();

        const char* valStart = p;
        if (valStart >= end) return false;
        const bool isRecipesArray = (keyToken == "\"recipes\"" && *valStart == '[');
        if (!scanValue()) return false;
        const char* valEnd = p;

        outFiltered.append(keyToken);
        outFiltered.push_back(':');
        if (isRecipesArray) {
            outFiltered.append("[]");
            strippedAny = true;
        } else {
            outFiltered.append(valStart, static_cast<size_t>(valEnd - valStart));
        }
    }
}

SaxParseOutcome parseJsonWithDuplicateCheck(std::string_view text, bool skip_top_level_recipes = false) {
    SaxParseOutcome outcome;
    std::string filtered;
    std::string_view parseView = text;
    if (skip_top_level_recipes && stripTopLevelRecipesValue(text, filtered)) {
        parseView = filtered;
    }
    DomWithDuplicateKeySax sax(parseView, outcome, skip_top_level_recipes);
    if (!json::sax_parse(parseView.begin(), parseView.end(), &sax)) {
        outcome.ok = false;
    }
    return outcome;
}

// ============================================================================
// Raw Entry & Shard Tracking Structures
// ============================================================================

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

// ============================================================================
// Built-in Field Shadowing Helpers (§2.5, §5.5, V-ATTR-2)
// ============================================================================

bool isBuiltinEntityField(std::string_view entity_kind, std::string_view attr_name) {
    if (entity_kind == "machine") {
        return attr_name == "id" || attr_name == "speed";
    }
    if (entity_kind == "recipe") {
        return attr_name == "id" || attr_name == "time" || attr_name == "time_raw" ||
               attr_name == "input_items_total" || attr_name == "input_fluids_total" ||
               attr_name == "output_items_total" || attr_name == "output_fluids_total";
    }
    if (entity_kind == "port") {
        return attr_name == "dir" || attr_name == "amount" || attr_name == "chance" ||
               attr_name == "catalyst" || attr_name == "index" ||
               attr_name == "base_resource" || attr_name == "resource";
    }
    if (entity_kind == "resource") {
        return attr_name == "id";
    }
    if (entity_kind == "option") {
        return attr_name == "key" || attr_name == "id";
    }
    if (entity_kind == "game") {
        return attr_name == "ticks_per_second" || attr_name == "id";
    }
    return false;
}

bool isSuitableWidgetForType(ParameterType type, UiWidget widget) {
    switch (type) {
        case ParameterType::Number:
        case ParameterType::Int:
            return widget == UiWidget::Slider || widget == UiWidget::Drag ||
                   widget == UiWidget::Input || widget == UiWidget::Stepper;
        case ParameterType::Bool:
            return widget == UiWidget::Checkbox;
        case ParameterType::Enum:
        case ParameterType::ResourceChoice:
            return widget == UiWidget::Combo;
        case ParameterType::Slots:
            return widget == UiWidget::SlotRow;
    }
    return false;
}

std::optional<UiWidget> parseUiWidget(std::string_view s) {
    if (s == "slider") return UiWidget::Slider;
    if (s == "drag") return UiWidget::Drag;
    if (s == "input") return UiWidget::Input;
    if (s == "stepper") return UiWidget::Stepper;
    if (s == "checkbox") return UiWidget::Checkbox;
    if (s == "combo") return UiWidget::Combo;
    if (s == "slot_row") return UiWidget::SlotRow;
    return std::nullopt;
}

// ============================================================================
// PackageLoader Context Class
// ============================================================================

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

    bool loadFromManifestText(std::string_view manifest_text, const std::string& manifest_rel_name) {
        using Clock = std::chrono::steady_clock;
        const auto t0 = Clock::now();

        if (checkCancelled()) {
            return false;
        }

        // Stage 0: Parse manifest & shards
        reportProgress("Parsing manifest", 0.0f);
        recordLoadedFile(manifest_rel_name, manifest_text.size());
        if (!runStage0(manifest_text, manifest_rel_name)) {
            const auto t_fail = Clock::now();
            m_report.timing_ms.parse =
                std::chrono::duration<double, std::milli>(t_fail - t0).count();
            m_report.timing_ms.total = m_report.timing_ms.parse;
            return false;
        }
        const auto t1 = Clock::now();
        m_report.timing_ms.parse = std::chrono::duration<double, std::milli>(t1 - t0).count();

        if (checkCancelled()) {
            m_report.timing_ms.total = m_report.timing_ms.parse;
            return false;
        }

        auto finishCancelled = [&]() {
            const auto t_cancel = Clock::now();
            m_report.timing_ms.compile = std::chrono::duration<double, std::milli>(t_cancel - t1).count();
            m_report.timing_ms.total = std::chrono::duration<double, std::milli>(t_cancel - t0).count();
            return false;
        };

        // Stage 1: game, resource_kinds, attributes
        reportProgress("Loading metadata & attributes", 0.35f);
        runStage1();
        if (checkCancelled()) return finishCancelled();

        // Stage 2: resources
        reportProgress("Loading resources", 0.37f);
        runStage2();
        if (checkCancelled()) return finishCancelled();

        // Stage 3: option_sets & tables
        reportProgress("Loading option sets & tables", 0.40f);
        runStage3();
        if (checkCancelled()) return finishCancelled();

        // Stage 4: parameters & globals
        reportProgress("Loading parameters & globals", 0.42f);
        runStage4();
        if (checkCancelled()) return finishCancelled();

        // Stage 5: metrics
        reportProgress("Loading metrics", 0.44f);
        runStage5();
        if (checkCancelled()) return finishCancelled();

        // Stage 6: profiles
        reportProgress("Loading profiles", 0.46f);
        runStage6();
        if (checkCancelled()) return finishCancelled();

        // Stage 7: machines
        reportProgress("Loading machines", 0.48f);
        runStage7();
        if (checkCancelled()) return finishCancelled();

        if (!m_skipRecipes) {
            // Stage 8: recipes
            reportProgress("Validating recipes", 0.50f);
            runStage8();
            if (checkCancelled()) return finishCancelled();

            // Stage 8b: recipe_picker UI config (ADD-3 §4, V-UI-4)
            reportProgress("Loading UI configuration", 0.90f);
            runStage8bRecipePicker();
            if (checkCancelled()) return finishCancelled();

            // Stage 8c: totals_sections & standalone panels UI config (ADD-3 §5, V-UI-5)
            reportProgress("Loading panel configuration", 0.93f);
            runStage8cTotalsAndPanels();
            if (checkCancelled()) return finishCancelled();

            // Stage 9: V-W-2 unused warnings & base EvalEnv assembly
            reportProgress("Finalizing package", 0.96f);
            runStage9();
            if (checkCancelled()) return finishCancelled();
        }

        reportProgress("Package loaded", 1.0f);

        const auto t2 = Clock::now();
        m_report.timing_ms.compile = std::chrono::duration<double, std::milli>(t2 - t1).count();
        m_report.timing_ms.total = std::chrono::duration<double, std::milli>(t2 - t0).count();

        return true;
    }

    void addFatal(
        std::string rule_id,
        std::string file,
        std::string json_pointer,
        std::string message,
        size_t line = 0,
        size_t col = 0,
        std::string subject = {}) {
        m_report.fatal = true;
        LoadDiagnostic d;
        d.severity = DiagnosticSeverity::Fatal;
        d.rule_id = std::move(rule_id);
        d.file = std::move(file);
        d.json_pointer = std::move(json_pointer);
        d.line = line;
        d.column = col;
        d.subject = std::move(subject);
        d.entity = currentEntityString();
        d.message = std::move(message);
        d.formatted = formatDiagnostic(d);
        m_report.errors.push_back(std::move(d));
    }

private:
    std::string currentEntityString() const {
        if (!m_currentEntity.empty()) {
            return m_currentEntity;
        }
        if (!m_currentEntityId.empty()) {
            std::string out;
            out.reserve(m_currentEntityPrefix.size() + m_currentEntityId.size());
            out.append(m_currentEntityPrefix);
            out.append(m_currentEntityId);
            return out;
        }
        return {};
    }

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

    static void setCause(std::string& out_cause, std::string cause) {
        if (out_cause.empty() && !cause.empty()) {
            out_cause = std::move(cause);
        }
    }

    size_t recordLoadedFile(const std::string& rel_path, uint64_t bytes) {
        auto it = m_loadedFileIndex.find(rel_path);
        if (it != m_loadedFileIndex.end()) {
            return it->second;
        }
        const size_t idx = m_report.loaded_files.size();
        m_loadedFileIndex.emplace(rel_path, idx);
        m_report.loaded_files.push_back(LoadedFileInfo{rel_path, bytes, 0});
        return idx;
    }

    void incrementFileRecipes(const std::string& rel_path) {
        auto it = m_loadedFileIndex.find(rel_path);
        if (it != m_loadedFileIndex.end()) {
            ++m_report.loaded_files[it->second].recipes;
        }
    }

    std::string resolveDropRoot(const std::string& entity_key) const {
        std::string cur = entity_key;
        for (int depth = 0; depth < 32; ++depth) {
            auto it = m_report.drop_root.find(cur);
            if (it == m_report.drop_root.end() || it->second.empty() || it->second == cur) {
                break;
            }
            cur = it->second;
        }
        return cur;
    }

    void recordCascadeDrop(
        const std::string& singular_kind,
        const std::string& id,
        const std::string& cause_key) {
        if (id.empty() || cause_key.empty()) {
            return;
        }
        std::string key = singular_kind + ":" + id;
        std::string root = resolveDropRoot(cause_key);
        if (!root.empty() && root != key) {
            m_report.drop_root.emplace(std::move(key), std::move(root));
        }
    }

    static std::string compileErrorSubject(const expr::CompileError& cerr) {
        if (cerr.offending_symbol.empty()) {
            return {};
        }
        switch (cerr.offending_kind) {
            case expr::OffendingSymbolKind::Parameter:
                return "param." + cerr.offending_symbol;
            case expr::OffendingSymbolKind::Global:
                return "global." + cerr.offending_symbol;
            default:
                return cerr.offending_symbol;
        }
    }

    static std::string formatDiagnostic(const LoadDiagnostic& d) {
        std::ostringstream oss;
        if (!d.file.empty()) {
            oss << d.file;
            if (d.json_pointer.empty() && d.line > 0) {
                oss << ":" << d.line << ":" << d.column << ": ";
            } else {
                oss << ": ";
            }
        }
        if (!d.json_pointer.empty()) {
            oss << d.json_pointer << ": ";
            if (d.line > 0) {
                oss << d.line << ":" << d.column << ": ";
            }
        }
        oss << d.message;
        return oss.str();
    }

    void addError(
        std::string rule_id,
        std::string file,
        std::string json_pointer,
        std::string message,
        size_t line = 0,
        size_t col = 0,
        std::string subject = {}) {
        LoadDiagnostic d;
        d.severity = DiagnosticSeverity::Error;
        d.rule_id = std::move(rule_id);
        d.file = std::move(file);
        d.json_pointer = std::move(json_pointer);
        d.line = line;
        d.column = col;
        d.subject = std::move(subject);
        d.entity = currentEntityString();
        d.message = std::move(message);
        d.formatted = formatDiagnostic(d);
        m_report.errors.push_back(std::move(d));
    }

    void addCompileError(
        const expr::CompileError& cerr,
        std::string file,
        std::string json_pointer,
        std::string override_rule_id = {},
        std::string suffix_msg = {}) {
        LoadDiagnostic d;
        d.severity = DiagnosticSeverity::Error;
        d.rule_id = override_rule_id.empty() ? cerr.rule_id : std::move(override_rule_id);
        d.file = std::move(file);
        d.json_pointer = std::move(json_pointer);
        d.line = cerr.line;
        d.column = cerr.column;
        d.subject = compileErrorSubject(cerr);
        d.entity = currentEntityString();
        d.message = cerr.message + suffix_msg;
        expr::CompileError adjusted = cerr;
        adjusted.message = d.message;
        d.formatted = expr::formatCompileError(adjusted, d.file, d.json_pointer, true);
        m_report.errors.push_back(std::move(d));
    }

    void addWarning(
        std::string rule_id,
        std::string file,
        std::string json_pointer,
        std::string message,
        std::string subject = {},
        std::string_view waiver_target = {}) {
        if (!waiver_target.empty() && m_pkg.isWarningWaived(rule_id, waiver_target)) {
            m_report.recordWaivedWarning(rule_id);
            return;
        }
        LoadDiagnostic d;
        d.severity = DiagnosticSeverity::Warning;
        d.rule_id = std::move(rule_id);
        d.file = std::move(file);
        d.json_pointer = std::move(json_pointer);
        d.subject = std::move(subject);
        d.entity = currentEntityString();
        d.message = std::move(message);
        d.formatted = formatDiagnostic(d);
        m_report.warnings.push_back(std::move(d));
    }

    void markDropped(const std::string& kind, const std::string& id) {
        if (!id.empty()) {
            addUnique(m_report.dropped[kind], id);
        }
    }

    std::string formatUnknownFieldMessage(
        std::string_view key,
        std::span<const std::string> allowed_keys) {
        std::string msg = "unknown field '" + std::string(key) + "'";
        auto sug = expr::findBestSuggestion(key, allowed_keys, &m_suggestionBudget);
        if (sug.has_value()) {
            msg += " (did you mean '" + *sug + "'?)";
        }
        return msg;
    }

    bool checkAllowedKeys(
        const json& obj,
        const std::string& file,
        const std::string& base_ptr,
        std::span<const std::string> allowed_keys) {
        bool ok = true;
        for (auto it = obj.begin(); it != obj.end(); ++it) {
            const std::string& k = it.key();
            if (std::find(allowed_keys.begin(), allowed_keys.end(), k) == allowed_keys.end()) {
                std::string ptr = (base_ptr == "/") ? ("/" + k) : (base_ptr + "/" + k);
                addError("V-STRUCT-1", file, ptr, formatUnknownFieldMessage(k, allowed_keys), 0, 0, k);
                ok = false;
            }
        }
        if (obj.contains("notes") && !obj["notes"].is_string()) {
            std::string ptr = (base_ptr == "/") ? "/notes" : (base_ptr + "/notes");
            addError("V-STRUCT-2", file, ptr,
                     "expected string for 'notes', got " + jsonTypeName(obj["notes"]), 0, 0, "notes");
            ok = false;
        }
        return ok;
    }

    // Secondary error suppression check (§9.1):
    // Returns the causing failed entity key ("kind:id") if the CompileError was caused by
    // referencing an entity that already failed in an earlier validation stage.
    std::optional<std::string> findSecondaryCompileCause(const expr::CompileError& err) const {
        switch (err.offending_kind) {
            case expr::OffendingSymbolKind::Resource:
                if (m_failedResources.count(err.offending_symbol) > 0) {
                    return "resource:" + err.offending_symbol;
                }
                return std::nullopt;
            case expr::OffendingSymbolKind::Table:
                if (m_failedTables.count(err.offending_symbol) > 0) {
                    return "table:" + err.offending_symbol;
                }
                return std::nullopt;
            case expr::OffendingSymbolKind::OptionKey:
                if (m_failedOptionSets.count(err.offending_parent) > 0) {
                    return "option_set:" + err.offending_parent;
                }
                return std::nullopt;
            case expr::OffendingSymbolKind::Parameter:
                if (m_failedParameters.count(err.offending_symbol) > 0) {
                    return "parameter:" + err.offending_symbol;
                }
                return std::nullopt;
            case expr::OffendingSymbolKind::Global:
                if (m_failedGlobals.count(err.offending_symbol) > 0) {
                    return "global:" + err.offending_symbol;
                }
                return std::nullopt;
            case expr::OffendingSymbolKind::Attribute: {
                if (m_failedOptionSets.count(err.offending_parent) > 0) {
                    return "option_set:" + err.offending_parent;
                }
                auto it = m_failedAttrs.find(err.offending_parent);
                if (it != m_failedAttrs.end() && it->second.count(err.offending_symbol) > 0) {
                    return "attribute:" + err.offending_parent + "." + err.offending_symbol;
                }
                return std::nullopt;
            }
            default:
                return std::nullopt;
        }
    }

    // Checks if a compiled expression references any entity that failed in an earlier stage,
    // returning the causing failed entity key ("kind:id") if so.
    std::optional<std::string> findFailedEntityCause(const expr::CompiledExpr& comp) const {
        for (const auto& g : comp.referenced_globals) {
            if (m_failedGlobals.count(g)) return "global:" + g;
        }
        for (const auto& p : comp.referenced_params) {
            if (m_failedParameters.count(p)) return "parameter:" + p;
        }
        for (const auto& t : comp.referenced_tables) {
            if (m_failedTables.count(t)) return "table:" + t;
        }
        for (const auto& r : comp.referenced_resources) {
            if (m_failedResources.count(r)) return "resource:" + r;
        }
        auto checkAttrs = [&](const std::string& kind,
                              const std::vector<std::string>& attrs) -> std::optional<std::string> {
            auto it = m_failedAttrs.find(kind);
            if (it == m_failedAttrs.end()) return std::nullopt;
            for (const auto& a : attrs) {
                if (it->second.count(a)) return "attribute:" + kind + "." + a;
            }
            return std::nullopt;
        };
        if (auto c = checkAttrs("machine", comp.referenced_machine_attrs)) return c;
        if (auto c = checkAttrs("recipe", comp.referenced_recipe_attrs)) return c;
        if (auto c = checkAttrs("port", comp.referenced_port_attrs)) return c;
        if (auto c = checkAttrs("resource", comp.referenced_resource_attrs)) return c;
        return std::nullopt;
    }

    void recordExprUsage(const expr::CompiledExpr& comp, bool in_resource_expr = false) {
        for (const auto& t : comp.referenced_tables) {
            m_usedTables.insert(t);
        }
        for (const auto& r : comp.referenced_resources) {
            m_usedResources.insert(r);
        }
        for (const auto& p : comp.referenced_params) {
            m_usedParameters.insert(p);
        }
        if (in_resource_expr) {
            for (const auto& a : comp.referenced_resource_attrs) {
                m_resourceAttrsUsedInResourceExpr.insert(a);
            }
            for (const auto& a : comp.referenced_machine_attrs) {
                m_machineAttrsUsedInResourceExpr.insert(a);
            }
            for (const auto& a : comp.referenced_recipe_attrs) {
                m_recipeAttrsUsedInResourceExpr.insert(a);
            }
            for (const auto& a : comp.referenced_port_attrs) {
                m_portAttrsUsedInResourceExpr.insert(a);
            }
        }
    }

    // ========================================================================
    // Stage 0: Manifest & Shard Loading (§2.1–§2.9, F-1..F-5, V-INC-1..3)
    // ========================================================================

    static bool pathEscapesRoot(const std::filesystem::path& rel_path) {
        if (rel_path.is_absolute()) {
            return true;
        }
        int depth = 0;
        for (const auto& part : rel_path.lexically_normal()) {
            if (part == "." || part.empty()) {
                continue;
            }
            if (part == "..") {
                --depth;
                if (depth < 0) {
                    return true;
                }
            } else {
                ++depth;
            }
        }
        return depth < 0;
    }

    static bool iconRootEscapesGameDir(const std::filesystem::path& rel_path) {
        if (rel_path.is_absolute()) {
            return true;
        }
        // icon_root may go up at most 1 level (into <game>/, e.g. "../icons" per §2.1)
        int depth = 0;
        for (const auto& part : rel_path.lexically_normal()) {
            if (part == "." || part.empty()) {
                continue;
            }
            if (part == "..") {
                --depth;
                if (depth < -1) {
                    return true;
                }
            } else {
                ++depth;
            }
        }
        return depth < -1;
    }

    void processDuplicateKeysFromSax(
        const std::string& file,
        const std::vector<DuplicateKeyInfo>& dup_keys) {
        for (const auto& dk : dup_keys) {
            addError(
                "V-ID-2", file, dk.json_pointer,
                "duplicate key '" + dk.key + "' in JSON object (keeping first definition)");
        }
    }

    bool collectTopLevelSections(
        const json& root,
        const std::string& file,
        bool is_manifest) {
        static const std::vector<std::string> kManifestKeys = {
            "attributes", "game", "globals", "icon_root", "id_aliases", "include", "machines",
            "metrics", "notes", "option_sets", "panels", "parameters", "profiles",
            "recipe_picker", "recipes", "resource_kinds", "resources", "schema_version",
            "tables", "totals_sections", "ui_icons", "units", "waive_warnings"
        };
        static const std::vector<std::string> kShardKeys = {
            "attributes", "globals", "id_aliases", "machines", "metrics", "notes",
            "option_sets", "panels", "parameters", "profiles", "recipe_picker", "recipes",
            "resource_kinds", "resources", "tables", "totals_sections", "ui_icons", "waive_warnings"
        };
        static const std::unordered_set<std::string> kManifestOnlyKeys = {
            "schema_version", "game", "units", "include", "icon_root"
        };

        if (!is_manifest) {
            // Check V-INC-3 (manifest-only key in shard) and V-STRUCT-1 (unknown top-level key in shard)
            bool shard_ok = true;
            for (auto it = root.begin(); it != root.end(); ++it) {
                const std::string& k = it.key();
                if (kManifestOnlyKeys.count(k)) {
                    addError("V-INC-3", file, "/" + k,
                             "shards cannot define manifest-only key '" + k + "'");
                    shard_ok = false;
                } else if (std::find(kShardKeys.begin(), kShardKeys.end(), k) == kShardKeys.end()) {
                    addError("V-STRUCT-1", file, "/" + k,
                             formatUnknownFieldMessage(k, kShardKeys));
                    shard_ok = false;
                }
            }
            if (!shard_ok) {
                markDropped("shards", file);
                return false;
            }
        } else {
            checkAllowedKeys(root, file, "/", kManifestKeys);
        }

        // Map sections merged by key (V-ID-2 across shards)
        auto mergeMapSection = [&](const char* key_name,
                                   const char* drop_kind,
                                   std::vector<std::string>& order_vec,
                                   std::unordered_map<std::string, RawEntry>& target_map) {
            if (!root.contains(key_name)) {
                return;
            }
            const json& sec = root[key_name];
            std::string sec_ptr = std::string("/") + key_name;
            if (!sec.is_object()) {
                addError("V-STRUCT-2", file, sec_ptr,
                         std::string("expected object for '") + key_name + "', got " + jsonTypeName(sec));
                return;
            }
            for (auto it = sec.begin(); it != sec.end(); ++it) {
                const std::string& id = it.key();
                if (id == "notes" && it.value().is_string()) {
                    continue;
                }
                std::string entry_ptr = sec_ptr + "/" + id;
                auto existing = target_map.find(id);
                if (existing != target_map.end()) {
                    addError("V-ID-2", file, entry_ptr,
                             std::string("duplicate ") + drop_kind + " id '" + id +
                                 "' (first defined at " + existing->second.file + ": " +
                                 existing->second.json_pointer + ")");
                    markDropped(drop_kind, id);
                    continue;
                }
                order_vec.push_back(id);
                target_map.emplace(id, RawEntry{file, entry_ptr, it.value()});
            }
        };

        mergeMapSection("resource_kinds", "resource_kinds", m_resourceKindOrder, m_rawResourceKinds);
        mergeMapSection("tables", "tables", m_tableOrder, m_rawTables);
        mergeMapSection("option_sets", "option_sets", m_optionSetOrder, m_rawOptionSets);
        mergeMapSection("parameters", "parameters", m_parameterOrder, m_rawParameters);
        mergeMapSection("globals", "globals", m_globalOrder, m_rawGlobals);
        mergeMapSection("metrics", "metrics", m_metricOrder, m_rawMetrics);
        mergeMapSection("profiles", "profiles", m_profileOrder, m_rawProfiles);
        mergeMapSection("id_aliases", "id_aliases", m_idAliasOrder, m_rawIdAliases);

        // /attributes is merged at the 2nd level: /attributes/<entity_kind>/<attr> (§2.9, R2-12)
        if (root.contains("attributes")) {
            const json& attrs_sec = root["attributes"];
            if (!attrs_sec.is_object()) {
                addError("V-STRUCT-2", file, "/attributes",
                         "expected object for 'attributes', got " + jsonTypeName(attrs_sec));
            } else {
                static const std::vector<std::string> kAttrEntityKinds = {
                    "machine", "notes", "port", "recipe", "resource"
                };
                checkAllowedKeys(attrs_sec, file, "/attributes", kAttrEntityKinds);
                for (const char* ek : {"machine", "recipe", "port", "resource"}) {
                    if (!attrs_sec.contains(ek)) {
                        continue;
                    }
                    const json& ek_obj = attrs_sec[ek];
                    std::string ek_ptr = std::string("/attributes/") + ek;
                    if (!ek_obj.is_object()) {
                        addError("V-STRUCT-2", file, ek_ptr,
                                 std::string("expected object for '") + ek_ptr + "', got " +
                                     jsonTypeName(ek_obj));
                        continue;
                    }
                    auto& target_map = m_rawAttributes[ek];
                    auto& order_vec = m_attributeOrder[ek];
                    for (auto it = ek_obj.begin(); it != ek_obj.end(); ++it) {
                        const std::string& attr_name = it.key();
                        if (attr_name == "notes" && it.value().is_string()) {
                            continue;
                        }
                        std::string attr_ptr = ek_ptr + "/" + attr_name;
                        auto existing = target_map.find(attr_name);
                        if (existing != target_map.end()) {
                            addError("V-ID-2", file, attr_ptr,
                                     std::string("duplicate ") + ek + " attribute '" + attr_name +
                                         "' (first defined at " + existing->second.file + ": " +
                                         existing->second.json_pointer + ")");
                            markDropped("attributes", std::string(ek) + "." + attr_name);
                            continue;
                        }
                        order_vec.push_back(attr_name);
                        target_map.emplace(attr_name, RawEntry{file, attr_ptr, it.value()});
                    }
                }
            }
        }

        // Array sections: resources, machines, recipes
        auto appendArraySection = [&](const char* key_name, std::vector<RawArrayItem>& target_vec) {
            if (!root.contains(key_name)) {
                return;
            }
            const json& arr = root[key_name];
            std::string sec_ptr = std::string("/") + key_name;
            if (!arr.is_array()) {
                addError("V-STRUCT-2", file, sec_ptr,
                         std::string("expected array for '") + key_name + "', got " + jsonTypeName(arr));
                return;
            }
            for (size_t i = 0; i < arr.size(); ++i) {
                target_vec.push_back(RawArrayItem{
                    file,
                    sec_ptr + "/" + std::to_string(i),
                    i,
                    arr[i]
                });
            }
        };

        appendArraySection("resources", m_rawResources);
        appendArraySection("ui_icons", m_rawUiIcons);
        appendArraySection("machines", m_rawMachines);
        appendArraySection("recipes", m_rawRecipes);
        appendArraySection("waive_warnings", m_rawWaivers);

        if (root.contains("recipe_picker")) {
            const json& rp = root["recipe_picker"];
            if (!rp.is_object()) {
                addError("V-STRUCT-2", file, "/recipe_picker",
                         "expected object for 'recipe_picker', got " + jsonTypeName(rp));
            } else {
                m_rawRecipePickers.push_back(RawEntry{file, "/recipe_picker", rp});
            }
        }

        if (root.contains("totals_sections")) {
            const json& ts = root["totals_sections"];
            if (!ts.is_array()) {
                addError("V-STRUCT-2", file, "/totals_sections",
                         "expected array for 'totals_sections', got " + jsonTypeName(ts));
            } else {
                m_hasRawTotalsSections = true;
                for (size_t i = 0; i < ts.size(); ++i) {
                    m_rawTotalsSections.push_back(RawArrayItem{
                        file,
                        "/totals_sections/" + std::to_string(i),
                        i,
                        ts[i]
                    });
                }
            }
        }

        appendArraySection("panels", m_rawPanels);

        return true;
    }

    bool runStage0(std::string_view manifest_text, const std::string& manifest_rel_name) {
        SaxParseOutcome parsed = parseJsonWithDuplicateCheck(manifest_text, m_skipRecipes);
        if (!parsed.ok) {
            addFatal(
                "F-2", manifest_rel_name, "",
                "JSON parse error: " + parsed.error_message,
                parsed.error_line, parsed.error_col);
            return false;
        }
        if (!parsed.root.is_object()) {
            addFatal("F-2", manifest_rel_name, "/", "manifest root must be a JSON object");
            return false;
        }

        const json& m = parsed.root;
        m_manifestJson = m;

        // F-3: schema_version
        if (!m.contains("schema_version")) {
            addFatal("F-3", manifest_rel_name, "/schema_version",
                     "missing required 'schema_version' (this build reads 4)");
            return false;
        }
        if (!m["schema_version"].is_number_integer()) {
            addFatal("F-3", manifest_rel_name, "/schema_version",
                     "unsupported schema version (expected integer 4)");
            return false;
        }
        int ver = m["schema_version"].get<int>();
        if (ver != 4) {
            addFatal("F-3", manifest_rel_name, "/schema_version",
                     "unsupported schema version " + std::to_string(ver) + " (this build reads 4)");
            return false;
        }
        m_pkg.schema_version = 4;

        // F-4: game.id
        if (!m.contains("game") || !m["game"].is_object()) {
            addFatal("F-4", manifest_rel_name, "/game", "missing required 'game' object");
            return false;
        }
        const json& game_obj = m["game"];
        if (!game_obj.contains("id") || !game_obj["id"].is_string()) {
            addFatal("F-4", manifest_rel_name, "/game/id",
                     "required string matching [a-z0-9_-]+");
            return false;
        }
        std::string game_id = game_obj["id"].get<std::string>();
        if (!expr::isValidSlugId(game_id)) {
            addFatal("F-4", manifest_rel_name, "/game/id",
                     "invalid game id '" + game_id + "' (required string matching [a-z0-9_-]+)");
            return false;
        }
        m_pkg.game.id = game_id;
        m_report.game_id = game_id;

        // F-5: units
        if (!m.contains("units") || !m["units"].is_object()) {
            addFatal("F-5", manifest_rel_name, "/units", "missing required 'units' object");
            return false;
        }
        const json& units_obj = m["units"];
        if (!units_obj.contains("recipe_time") || !units_obj["recipe_time"].is_string()) {
            addFatal("F-5", manifest_rel_name, "/units/recipe_time",
                     "required string ('s' or 'tick')");
            return false;
        }
        std::string rt_str = units_obj["recipe_time"].get<std::string>();
        if (rt_str == "s") {
            m_pkg.units.recipe_time = RecipeTimeUnit::Seconds;
        } else if (rt_str == "tick") {
            m_pkg.units.recipe_time = RecipeTimeUnit::Ticks;
        } else {
            addFatal("F-5", manifest_rel_name, "/units/recipe_time",
                     "'" + rt_str + "' is not one of s, tick");
            return false;
        }

        if (!units_obj.contains("default_rate") || !units_obj["default_rate"].is_string()) {
            addFatal("F-5", manifest_rel_name, "/units/default_rate",
                     "required string ('tick', 's', 'min', or 'h')");
            return false;
        }
        std::string dr_str = units_obj["default_rate"].get<std::string>();
        auto dr_opt = rateUnitFromString(dr_str);
        if (!dr_opt.has_value()) {
            addFatal("F-5", manifest_rel_name, "/units/default_rate",
                     "'" + dr_str + "' is not one of tick, s, min, h");
            return false;
        }
        m_pkg.units.default_rate = *dr_opt;

        if (units_obj.contains("ticks_per_second")) {
            if (!units_obj["ticks_per_second"].is_number()) {
                addFatal("F-5", manifest_rel_name, "/units/ticks_per_second",
                         "ticks_per_second must be a number > 0");
                return false;
            }
            double tps = units_obj["ticks_per_second"].get<double>();
            if (!std::isfinite(tps) || tps <= 0.0) {
                addFatal("F-5", manifest_rel_name, "/units/ticks_per_second",
                         "ticks_per_second must be > 0");
                return false;
            }
            m_pkg.units.ticks_per_second = tps;
            m_pkg.units.has_ticks_per_second = true;
        } else if (m_pkg.units.recipe_time == RecipeTimeUnit::Ticks ||
                   m_pkg.units.default_rate == RateUnit::PerTick) {
            addFatal("F-5", manifest_rel_name, "/units/ticks_per_second",
                     "ticks_per_second is required when recipe_time or default_rate is 'tick'");
            return false;
        }

        // Now process any non-fatal duplicate keys from the manifest SAX pass
        processDuplicateKeysFromSax(manifest_rel_name, parsed.duplicate_keys);

        static const std::vector<std::string> kUnitsKeys = {
            "default_rate", "notes", "recipe_time", "ticks_per_second"
        };
        checkAllowedKeys(units_obj, manifest_rel_name, "/units", kUnitsKeys);

        // icon_root (§2.1, V-INC-3, V-STRUCT-2)
        std::string icon_root_rel = "icons";
        if (m.contains("icon_root")) {
            if (!m["icon_root"].is_string()) {
                addError("V-STRUCT-2", manifest_rel_name, "/icon_root",
                         "expected string for 'icon_root', got " + jsonTypeName(m["icon_root"]));
            } else {
                icon_root_rel = m["icon_root"].get<std::string>();
                if (iconRootEscapesGameDir(std::filesystem::path(icon_root_rel))) {
                    addError("V-INC-3", manifest_rel_name, "/icon_root",
                             "icon_root '" + icon_root_rel + "' escapes the game directory");
                }
            }
        }
        if (!m_packageRoot.empty()) {
            m_pkg.icon_root = (m_packageRoot / icon_root_rel).lexically_normal();
        } else {
            m_pkg.icon_root = std::filesystem::path(icon_root_rel).lexically_normal();
        }

        // Collect manifest sections first
        collectTopLevelSections(m, manifest_rel_name, true);
        if (checkCancelled()) {
            return false;
        }

        // Process include shards (§2.9, V-INC-1..3)
        if (m.contains("include")) {
            const json& inc = m["include"];
            if (!inc.is_array()) {
                addError("V-STRUCT-2", manifest_rel_name, "/include",
                         "expected array for 'include', got " + jsonTypeName(inc));
            } else {
                std::unordered_set<std::string> seen_shard_paths;
                seen_shard_paths.insert("game.json");
                std::vector<PendingShard> pending_shards;

                for (size_t i = 0; i < inc.size(); ++i) {
                    if (checkCancelled()) {
                        return false;
                    }
                    std::string ptr = "/include/" + std::to_string(i);
                    if (!inc[i].is_string()) {
                        addError("V-STRUCT-2", manifest_rel_name, ptr,
                                 "expected string in 'include', got " + jsonTypeName(inc[i]));
                        continue;
                    }
                    std::string raw_inc = inc[i].get<std::string>();
                    if (raw_inc.empty()) {
                        addError("V-INC-1", manifest_rel_name, ptr, "empty include path");
                        markDropped("include", raw_inc);
                        continue;
                    }

                    std::filesystem::path rel_inc(raw_inc);
                    if (pathEscapesRoot(rel_inc)) {
                        addError("V-INC-3", manifest_rel_name, ptr,
                                 "include path '" + raw_inc + "' escapes the package directory");
                        markDropped("include", raw_inc);
                        continue;
                    }

                    collectPendingShardsForInclude(
                        raw_inc, rel_inc, ptr, manifest_rel_name, seen_shard_paths, pending_shards);
                }

                const size_t total_shards = pending_shards.size();
                for (size_t si = 0; si < total_shards; ++si) {
                    if (checkCancelled()) {
                        return false;
                    }
                    const float frac = 0.05f + 0.30f * (static_cast<float>(si) / static_cast<float>(total_shards));
                    reportProgress(
                        "Parsing shards (" + std::to_string(si + 1) + "/" + std::to_string(total_shards) + ")",
                        frac);
                    const PendingShard& ps = pending_shards[si];
                    if (ps.virtual_text != nullptr) {
                        loadSingleShardText(ps.rel_name, *ps.virtual_text);
                    } else {
                        loadSingleShardFile(ps.rel_name, ps.full_path);
                    }
                }
            }
        }

        if (checkCancelled()) {
            return false;
        }
        reportProgress("Manifest & shards parsed", 0.35f);
        return true;
    }

    struct PendingShard {
        std::string rel_name;
        std::filesystem::path full_path;
        const std::string* virtual_text = nullptr;
    };

    void collectPendingShardsForInclude(
        const std::string& raw_inc,
        const std::filesystem::path& rel_inc,
        const std::string& inc_ptr,
        const std::string& manifest_rel_name,
        std::unordered_set<std::string>& seen_shard_paths,
        std::vector<PendingShard>& out_pending) {
        std::string norm_rel = rel_inc.lexically_normal().generic_string();
        if (norm_rel == ".") {
            norm_rel = "";
        }

        // 1. Check virtual shards first (for unit tests)
        if (m_virtualShards != nullptr && !m_virtualShards->empty()) {
            auto exact_it = m_virtualShards->find(norm_rel);
            if (exact_it != m_virtualShards->end() &&
                (raw_inc.empty() || raw_inc.back() != '/')) {
                if (seen_shard_paths.insert(norm_rel).second) {
                    out_pending.push_back(PendingShard{norm_rel, {}, &exact_it->second});
                }
                return;
            }

            // Check if norm_rel is a virtual directory prefix
            std::string prefix = norm_rel.empty() ? "" : (norm_rel + "/");
            std::vector<std::string> matched_virtual_files;
            for (const auto& [vpath, _] : *m_virtualShards) {
                std::string norm_vpath = std::filesystem::path(vpath).lexically_normal().generic_string();
                if (norm_vpath == "game.json") {
                    continue;
                }
                bool under_dir = prefix.empty() ||
                                 (norm_vpath.size() > prefix.size() &&
                                  norm_vpath.compare(0, prefix.size(), prefix) == 0);
                bool is_json = norm_vpath.size() >= 5 &&
                               norm_vpath.compare(norm_vpath.size() - 5, 5, ".json") == 0;
                if (under_dir && is_json) {
                    matched_virtual_files.push_back(vpath);
                }
            }
            if (!matched_virtual_files.empty()) {
                std::sort(matched_virtual_files.begin(), matched_virtual_files.end());
                for (const std::string& vf : matched_virtual_files) {
                    std::string norm_vf = std::filesystem::path(vf).lexically_normal().generic_string();
                    if (seen_shard_paths.insert(norm_vf).second) {
                        out_pending.push_back(PendingShard{norm_vf, {}, &m_virtualShards->at(vf)});
                    }
                }
                return;
            }
        }

        // 2. Check disk filesystem if packageRoot is provided
        if (!m_packageRoot.empty()) {
            std::error_code ec;
            std::filesystem::path full_path = m_packageRoot / rel_inc;
            std::filesystem::path canon_root = std::filesystem::weakly_canonical(m_packageRoot, ec);
            std::filesystem::path canon_target = std::filesystem::weakly_canonical(full_path, ec);

            // Verify canon_target is inside canon_root (V-INC-3)
            if (!ec) {
                auto rel_check = canon_target.lexically_relative(canon_root);
                if (rel_check.empty() || pathEscapesRoot(rel_check)) {
                    addError("V-INC-3", manifest_rel_name, inc_ptr,
                             "include path '" + raw_inc + "' escapes the package directory");
                    markDropped("include", raw_inc);
                    return;
                }
            }

            if (!std::filesystem::exists(full_path, ec)) {
                addError("V-INC-1", manifest_rel_name, inc_ptr,
                         "'" + raw_inc + "' not found");
                markDropped("include", raw_inc);
                return;
            }

            if (std::filesystem::is_directory(full_path, ec)) {
                std::vector<std::pair<std::string, std::filesystem::path>> dir_files;
                for (const auto& entry : std::filesystem::recursive_directory_iterator(
                         full_path, std::filesystem::directory_options::skip_permission_denied, ec)) {
                    if (ec) break;
                    if (!entry.is_regular_file(ec)) continue;
                    if (entry.path().extension() != ".json") continue;
                    std::filesystem::path canon_entry = std::filesystem::weakly_canonical(entry.path(), ec);
                    auto rel_to_root = canon_entry.lexically_relative(canon_root);
                    if (rel_to_root.empty() || pathEscapesRoot(rel_to_root)) {
                        addError("V-INC-3", manifest_rel_name, inc_ptr,
                                 "shard '" + entry.path().generic_string() + "' escapes the package directory");
                        continue;
                    }
                    std::string rel_generic = rel_to_root.generic_string();
                    if (rel_generic == "game.json") {
                        continue;
                    }
                    dir_files.emplace_back(rel_generic, entry.path());
                }
                // Sort by relative path in byte order (§2.9)
                std::sort(dir_files.begin(), dir_files.end(),
                          [](const auto& a, const auto& b) { return a.first < b.first; });

                for (const auto& [rel_str, fpath] : dir_files) {
                    if (seen_shard_paths.insert(rel_str).second) {
                        out_pending.push_back(PendingShard{rel_str, fpath, nullptr});
                    }
                }
                return;
            }

            if (std::filesystem::is_regular_file(full_path, ec)) {
                std::string rel_generic = canon_target.lexically_relative(canon_root).generic_string();
                if (rel_generic != "game.json" && seen_shard_paths.insert(rel_generic).second) {
                    out_pending.push_back(PendingShard{rel_generic, full_path, nullptr});
                }
                return;
            }
        }

        addError("V-INC-1", manifest_rel_name, inc_ptr, "'" + raw_inc + "' not found");
        markDropped("include", raw_inc);
    }

    void loadSingleShardFile(const std::string& rel_name, const std::filesystem::path& full_path) {
        std::ifstream ifs(full_path, std::ios::binary | std::ios::ate);
        if (!ifs) {
            addError("V-INC-1", rel_name, "", "cannot open shard file '" + rel_name + "'");
            markDropped("shards", rel_name);
            return;
        }
        const std::streamoff sz = ifs.tellg();
        std::string text;
        if (sz > 0) {
            text.resize(static_cast<size_t>(sz));
            ifs.seekg(0, std::ios::beg);
            ifs.read(text.data(), sz);
            text.resize(static_cast<size_t>(ifs.gcount()));
        }
        loadSingleShardText(rel_name, text);
    }

    void loadSingleShardText(const std::string& rel_name, std::string_view text) {
        recordLoadedFile(rel_name, text.size());
        SaxParseOutcome parsed = parseJsonWithDuplicateCheck(text, m_skipRecipes);
        if (!parsed.ok) {
            addError(
                "V-INC-2", rel_name, "",
                "JSON parse error: " + parsed.error_message,
                parsed.error_line, parsed.error_col);
            markDropped("shards", rel_name);
            return;
        }
        if (!parsed.root.is_object()) {
            addError("V-INC-2", rel_name, "/", "shard root must be a JSON object");
            markDropped("shards", rel_name);
            return;
        }
        processDuplicateKeysFromSax(rel_name, parsed.duplicate_keys);
        collectTopLevelSections(parsed.root, rel_name, false);
    }

    // ========================================================================
    // Stage 1: game, resource_kinds, attributes (§2.2, §2.4, §2.5)
    // ========================================================================

    void runStage1() {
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

    bool validateAttributeDeclaration(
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

    bool parseTypedAttrValue(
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

    bool validateEntityAttrs(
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

    void runStage2() {
        static const std::vector<std::string> kResourceKeys = {
            "attrs", "id", "kind", "name", "notes", "tags"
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

    void runStage3() {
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

    struct PendingParam {
        std::string id;
        RawEntry raw;
        ParameterDef def;
    };

    bool validateParamStructure(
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

    static expr::ParamCompileInfo makeParamCompileInfo(const ParameterDef& def) {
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

    expr::CompileEnv buildBaseCompileEnv() {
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

    bool compileParamStaticExprs(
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

    void runStage4() {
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

    void runStage5() {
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

    // ========================================================================
    // Stage 6: Profiles (§4.1–§4.3)
    // ========================================================================

    bool compileProfileMetricEntry(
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

    static Profile makeBuiltinDefaultProfile() {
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

    void runStage6() {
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
            "craft_time", "extends", "extra_ports", "icon_badge", "icon_param",
            "input_amount", "input_enabled", "let", "metrics", "node_view", "notes",
            "output_amount", "output_enabled", "params", "port_enabled",
            "recipe_visible_if", "requires", "visible_if"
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

    static bool isDisplayableScalarType(const expr::ExprType& t) {
        return t.kind == expr::ValueKind::Number ||
               t.kind == expr::ValueKind::Bool ||
               t.kind == expr::ValueKind::String;
    }

    bool validateIconEnumParamRef(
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

    bool compileIconBadgeVisibleIf(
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

    bool recompileInheritedIconBadges(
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

    bool compileNodeViewDisplayExpr(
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

    bool compileNodeViewVisibleIf(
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

    bool parseAndCompileNodeView(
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

    bool recompileInheritedNodeView(
        Profile& prof,
        const expr::CompileEnv& prof_env,
        const std::string& file,
        const std::string& nv_ptr,
        std::string& out_cascade_root,
        bool recompile_badges = true,
        bool recompile_rows = true) {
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

    bool parseAndCompileVisibilityField(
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

    bool mergeAndCompileProfile(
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

    // ========================================================================
    // Stage 7: Machines (§2.7)
    // ========================================================================

    void runStage7() {
        static const std::vector<std::string> kMachineKeys = {
            "attrs", "categories", "icon_badge", "icon_param", "id", "name",
            "notes", "profile", "speed", "visible_if"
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

    expr::CompileResult compileCachedWithProfile(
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

    void runStage8() {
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

    // ========================================================================
    // Stage 8b: Recipe Picker UI Configuration (ADD-3 §4, V-UI-4)
    // ========================================================================

    void runStage8bRecipePicker() {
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

    void runStage8cTotalsAndPanels() {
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

    // ========================================================================
    // Stage 9: Unused Entity Warnings (V-W-2) & Base EvalEnv (§2.9 item 5)
    // ========================================================================

    void runStage9() {
        // Also mark resources referenced through string attributes read by resource_expr (R2-08 item 2)
        if (!m_resourceAttrsUsedInResourceExpr.empty()) {
            for (const auto& res : m_pkg.resources) {
                for (const auto& attr_name : m_resourceAttrsUsedInResourceExpr) {
                    auto it = res.attrs.find(attr_name);
                    if (it != res.attrs.end() && it->second.isString() && !it->second.asString().empty()) {
                        m_usedResources.insert(it->second.asString());
                    }
                }
            }
        }
        if (!m_machineAttrsUsedInResourceExpr.empty()) {
            for (const auto& mach : m_pkg.machines) {
                for (const auto& attr_name : m_machineAttrsUsedInResourceExpr) {
                    auto it = mach.attrs.find(attr_name);
                    if (it != mach.attrs.end() && it->second.isString() && !it->second.asString().empty()) {
                        m_usedResources.insert(it->second.asString());
                    }
                }
            }
        }
        if (!m_recipeAttrsUsedInResourceExpr.empty()) {
            for (const auto& rec : m_pkg.recipes) {
                for (const auto& attr_name : m_recipeAttrsUsedInResourceExpr) {
                    auto it = rec.attrs.find(attr_name);
                    if (it != rec.attrs.end() && it->second.isString() && !it->second.asString().empty()) {
                        m_usedResources.insert(it->second.asString());
                    }
                }
            }
        }
        if (!m_portAttrsUsedInResourceExpr.empty()) {
            for (const auto& rec : m_pkg.recipes) {
                for (const auto& p : rec.in) {
                    for (const auto& attr_name : m_portAttrsUsedInResourceExpr) {
                        auto it = p.attrs.find(attr_name);
                        if (it != p.attrs.end() && it->second.isString() && !it->second.asString().empty()) {
                            m_usedResources.insert(it->second.asString());
                        }
                    }
                }
                for (const auto& p : rec.out) {
                    for (const auto& attr_name : m_portAttrsUsedInResourceExpr) {
                        auto it = p.attrs.find(attr_name);
                        if (it != p.attrs.end() && it->second.isString() && !it->second.asString().empty()) {
                            m_usedResources.insert(it->second.asString());
                        }
                    }
                }
            }
        }

        // Only emit V-W-2 when no entities were dropped due to errors (so failed entities don't
        // cause cascading false-positive unused warnings on the entities they referenced).
        if (m_report.errors.empty()) {
            for (const auto& p : m_pkg.parameters) {
                if (!m_usedParameters.count(p.id)) {
                    const RawEntry& raw = m_rawParameters.at(p.id);
                    addWarning("V-W-2", raw.file, raw.json_pointer,
                               "defined but not used by any profile", p.id,
                               "parameters/" + p.id);
                }
            }
            for (const auto& oset : m_pkg.option_sets) {
                if (!m_usedOptionSets.count(oset.id)) {
                    const RawEntry& raw = m_rawOptionSets.at(oset.id);
                    addWarning("V-W-2", raw.file, raw.json_pointer,
                               "option_set '" + oset.id + "' is defined but not used by any parameter or global",
                               oset.id,
                               "option_sets/" + oset.id);
                }
            }
            for (const auto& tbl : m_pkg.tables) {
                if (!m_usedTables.count(tbl.id)) {
                    const RawEntry& raw = m_rawTables.at(tbl.id);
                    addWarning("V-W-2", raw.file, raw.json_pointer,
                               "table '" + tbl.id + "' is defined but not used by any expression", tbl.id,
                               "tables/" + tbl.id);
                }
            }
            for (const auto& met : m_pkg.metrics) {
                if (!m_usedMetrics.count(met.id)) {
                    const RawEntry& raw = m_rawMetrics.at(met.id);
                    addWarning("V-W-2", raw.file, raw.json_pointer,
                               "metric '" + met.id + "' is defined but not used by any profile or recipe", met.id,
                               "metrics/" + met.id);
                }
            }
            for (size_t i = 0; i < m_pkg.machines.size(); ++i) {
                const auto& mach = m_pkg.machines[i];
                const bool used = (i < m_machineUsedFlags.size() && m_machineUsedFlags[i] != 0) ||
                                  m_usedMachines.count(mach.id) > 0;
                if (!used) {
                    addWarning("V-W-2", "game.json", "/machines/" + std::to_string(i),
                               "machine '" + mach.id + "' cannot run any loaded recipe", mach.id,
                               "machines/" + mach.id);
                }
            }
            for (size_t i = 0; i < m_pkg.resources.size(); ++i) {
                const auto& res = m_pkg.resources[i];
                const bool used = (i < m_resourceUsedFlags.size() && m_resourceUsedFlags[i] != 0) ||
                                  m_usedResources.count(res.id) > 0;
                if (!used) {
                    addWarning("V-W-2", "game.json", "/resources/" + std::to_string(i),
                               "resource '" + res.id + "' is not referenced by any recipe, profile, or parameter",
                               res.id,
                               "resources/" + res.id);
                }
            }
        }
        m_report.syncWaivedWarningsNote();

        // Populate m_pkg.base_eval_env
        expr::EvalEnv& env = m_pkg.base_eval_env;
        env.game_ticks_per_second = m_pkg.units.ticks_per_second;
        env.game_attrs = m_pkg.game.attrs;

        for (const auto& [k, decl] : m_pkg.attributes["machine"]) {
            env.machine_attr_defaults[k] = decl.default_value;
        }
        for (const auto& [k, decl] : m_pkg.attributes["recipe"]) {
            env.recipe_attr_defaults[k] = decl.default_value;
        }
        for (const auto& [k, decl] : m_pkg.attributes["port"]) {
            env.port_attr_defaults[k] = decl.default_value;
        }
        for (const auto& [k, decl] : m_pkg.attributes["resource"]) {
            env.resource_attr_defaults[k] = decl.default_value;
        }

        env.resources.reserve(m_pkg.resources.size());
        for (const auto& res : m_pkg.resources) {
            expr::ResourceEvalData rdata;
            rdata.tags = res.tag_set;
            rdata.attrs = res.attrs;
            env.resources[res.id] = std::move(rdata);
        }

        for (const auto& oset : m_pkg.option_sets) {
            expr::OptionSetEvalData odata;
            for (const auto& [ak, adecl] : oset.attrs) {
                odata.attr_defaults[ak] = adecl.default_value;
            }
            for (const auto& opt : oset.options) {
                odata.option_attrs[opt.key] = opt.attrs;
            }
            env.option_sets[oset.id] = std::move(odata);
        }

        for (const auto& tbl : m_pkg.tables) {
            if (tbl.kind == expr::TableKind::Array) {
                env.array_tables[tbl.id] = tbl.array_values;
            } else {
                env.object_tables[tbl.id] = tbl.object_values;
            }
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

    // Compiled expression cache (§2.9 item 2)
    std::unordered_map<ExpressionCacheKey, expr::CompileResult, ExpressionCacheKeyHash> m_exprCache;
    bool m_skipRecipes = false;
    const std::atomic<bool>* m_cancelFlag = nullptr;
    std::function<void(const LoadProgress&)> m_progressCb;
};

} // namespace

bool loadGamePackage(
    const std::filesystem::path& manifestOrDir,
    GamePackage& outPackage,
    LoadReport& outReport,
    bool ignoreErrors) {
    LoadOptions opts;
    opts.ignore_errors = ignoreErrors;
    return loadGamePackage(manifestOrDir, outPackage, outReport, opts);
}

bool loadGamePackage(
    const std::filesystem::path& manifestOrDir,
    GamePackage& outPackage,
    LoadReport& outReport,
    const LoadOptions& options) {
    outPackage = GamePackage{};
    outReport = LoadReport{};

    if (options.cancel_flag != nullptr && options.cancel_flag->load(std::memory_order_relaxed)) {
        outReport.cancelled = true;
        return false;
    }

    std::error_code ec;
    std::filesystem::path manifest_path = manifestOrDir;
    std::filesystem::path package_root = manifestOrDir.parent_path();

    if (std::filesystem::is_directory(manifestOrDir, ec)) {
        package_root = manifestOrDir;
        manifest_path = manifestOrDir / "game.json";
    }

    GamePackage working_pkg;
    working_pkg.package_root = package_root;
    working_pkg.manifest_path = manifest_path;

    PackageLoader loader(package_root, nullptr, working_pkg, outReport, options);

    if (!std::filesystem::exists(manifest_path, ec) ||
        !std::filesystem::is_regular_file(manifest_path, ec)) {
        loader.addFatal("F-1", manifest_path.generic_string(), "", "cannot open file");
        return false;
    }

    const auto io_start = std::chrono::steady_clock::now();
    std::ifstream ifs(manifest_path, std::ios::binary | std::ios::ate);
    if (!ifs) {
        loader.addFatal("F-1", manifest_path.generic_string(), "", "cannot open file");
        return false;
    }
    const std::streamoff sz = ifs.tellg();
    std::string manifest_text;
    if (sz > 0) {
        manifest_text.resize(static_cast<size_t>(sz));
        ifs.seekg(0, std::ios::beg);
        ifs.read(manifest_text.data(), sz);
        manifest_text.resize(static_cast<size_t>(ifs.gcount()));
    }
    const double manifest_io_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - io_start).count();

    if (options.cancel_flag != nullptr && options.cancel_flag->load(std::memory_order_relaxed)) {
        outReport.cancelled = true;
        return false;
    }

    std::string rel_name = manifest_path.filename().generic_string();
    if (rel_name.empty()) {
        rel_name = "game.json";
    }

    const bool stage_ok = loader.loadFromManifestText(manifest_text, rel_name);
    outReport.timing_ms.parse += manifest_io_ms;
    outReport.timing_ms.total += manifest_io_ms;
    if (!stage_ok || outReport.cancelled) {
        return false;
    }

    if (!outReport.errors.empty()) {
        if (!options.ignore_errors || outReport.fatal) {
            return false;
        }
        outReport.degraded = true;
    }

    outPackage = std::move(working_pkg);
    return true;
}

bool loadGamePackageFromMemory(
    std::string_view manifestJson,
    const std::unordered_map<std::string, std::string>& virtualShards,
    GamePackage& outPackage,
    LoadReport& outReport,
    bool ignoreErrors,
    const std::filesystem::path& packageRoot) {
    LoadOptions opts;
    opts.ignore_errors = ignoreErrors;
    return loadGamePackageFromMemory(manifestJson, virtualShards, outPackage, outReport, opts, packageRoot);
}

bool loadGamePackageFromMemory(
    std::string_view manifestJson,
    const std::unordered_map<std::string, std::string>& virtualShards,
    GamePackage& outPackage,
    LoadReport& outReport,
    const LoadOptions& options,
    const std::filesystem::path& packageRoot) {
    outPackage = GamePackage{};
    outReport = LoadReport{};

    if (options.cancel_flag != nullptr && options.cancel_flag->load(std::memory_order_relaxed)) {
        outReport.cancelled = true;
        return false;
    }

    GamePackage working_pkg;
    working_pkg.package_root = packageRoot;
    working_pkg.manifest_path = packageRoot.empty()
        ? std::filesystem::path("game.json")
        : (packageRoot / "game.json");

    PackageLoader loader(packageRoot, &virtualShards, working_pkg, outReport, options);
    if (!loader.loadFromManifestText(manifestJson, "game.json") || outReport.cancelled) {
        return false;
    }

    if (!outReport.errors.empty()) {
        if (!options.ignore_errors || outReport.fatal) {
            return false;
        }
        outReport.degraded = true;
    }

    outPackage = std::move(working_pkg);
    return true;
}

void checkMissingIcons(const GamePackage& package, LoadReport& inOutReport) {
    std::error_code ec;
    auto checkFile = [&](const std::filesystem::path& rel_icon,
                         const std::string& icon_key,
                         const std::string& json_ptr) {
        std::filesystem::path full = package.icon_root / rel_icon;
        if (!std::filesystem::exists(full, ec)) {
            if (package.isWarningWaived("V-W-1", icon_key)) {
                inOutReport.recordWaivedWarning("V-W-1");
                return;
            }
            LoadDiagnostic d;
            d.severity = DiagnosticSeverity::Warning;
            d.rule_id = "V-W-1";
            d.file = (std::filesystem::path("icons") / rel_icon).generic_string();
            d.json_pointer = json_ptr;
            d.subject = icon_key;
            d.message = d.file + " not found";
            d.formatted = d.message;
            inOutReport.warnings.push_back(std::move(d));
        }
    };

    for (size_t i = 0; i < package.resources.size(); ++i) {
        checkFile(
            std::filesystem::path("resources") / (package.resources[i].id + ".png"),
            "resources/" + package.resources[i].id,
            "/resources/" + std::to_string(i));
    }
    for (size_t i = 0; i < package.machines.size(); ++i) {
        checkFile(
            std::filesystem::path("machines") / (package.machines[i].id + ".png"),
            "machines/" + package.machines[i].id,
            "/machines/" + std::to_string(i));
    }
    for (const auto& oset : package.option_sets) {
        for (size_t i = 0; i < oset.options.size(); ++i) {
            checkFile(
                std::filesystem::path("options") / oset.id / (oset.options[i].key + ".png"),
                "options/" + oset.id + "/" + oset.options[i].key,
                "/option_sets/" + oset.id + "/options/" + std::to_string(i));
        }
    }
    for (size_t i = 0; i < package.ui_icons.size(); ++i) {
        checkFile(
            std::filesystem::path("ui") / (package.ui_icons[i].id + ".png"),
            "ui/" + package.ui_icons[i].id,
            "/ui_icons/" + std::to_string(i));
    }
    inOutReport.syncWaivedWarningsNote();
}

void ensureBuiltInDefaultProfile(GamePackage& pkg) {
    if (pkg.findProfile("default") != nullptr) {
        return;
    }
    Profile def;
    def.id = "default";
    def.craft_time_expr = "recipe.time / machine.speed";
    def.input_amount_expr = "port.amount * port.chance";
    def.output_amount_expr = "port.amount * port.chance";

    expr::CompileEnv cenv;
    cenv.context = expr::ExprContext::PreSolveCraftTime;
    auto ctRes = expr::compile(def.craft_time_expr, cenv, expr::ExpectedType::Number);
    if (ctRes.ok) {
        def.compiled_craft_time = std::move(ctRes.expr);
    }

    cenv.context = expr::ExprContext::RecipePortFormula;
    auto inRes = expr::compile(def.input_amount_expr, cenv, expr::ExpectedType::Number);
    if (inRes.ok) {
        def.compiled_input_amount = std::move(inRes.expr);
    }
    auto outRes = expr::compile(def.output_amount_expr, cenv, expr::ExpectedType::Number);
    if (outRes.ok) {
        def.compiled_output_amount = std::move(outRes.expr);
    }

    pkg.profile_index["default"] = pkg.profiles.size();
    pkg.profiles.push_back(std::move(def));
}

void ensureV3CompatProfile(GamePackage& pkg) {
    ensureBuiltInDefaultProfile(pkg);

    if (pkg.findParameter("clock") == nullptr) {
        ParameterDef pClock;
        pClock.id = "clock";
        pClock.label = "Clock speed";
        pClock.type = ParameterType::Number;
        pClock.has_default = true;
        pClock.default_value = ParamValue::number(100.0);
        pClock.unit = "%";
        pkg.parameter_index["clock"] = pkg.parameters.size();
        pkg.parameters.push_back(std::move(pClock));
    }

    if (pkg.findParameter("output_mult") == nullptr) {
        ParameterDef pMult;
        pMult.id = "output_mult";
        pMult.label = "Output multiplier";
        pMult.type = ParameterType::Number;
        pMult.has_default = true;
        pMult.default_value = ParamValue::number(100.0);
        pMult.unit = "%";
        pkg.parameter_index["output_mult"] = pkg.parameters.size();
        pkg.parameters.push_back(std::move(pMult));
    }

    if (pkg.findProfile("v3_compat") != nullptr) {
        return;
    }

    Profile prof;
    prof.id = "v3_compat";
    prof.params = {"clock", "output_mult"};
    prof.craft_time_expr = "recipe.time / (machine.speed * param.clock / 100)";
    prof.input_amount_expr = "port.amount * port.chance";
    prof.output_amount_expr = "port.amount * port.chance * param.output_mult / 100";

    expr::CompileEnv cenv;
    cenv.parameters["clock"] = {expr::ExprType::number(), false};
    cenv.parameters["output_mult"] = {expr::ExprType::number(), false};
    cenv.profile_params = {"clock", "output_mult"};

    cenv.context = expr::ExprContext::PreSolveCraftTime;
    auto ctRes = expr::compile(prof.craft_time_expr, cenv, expr::ExpectedType::Number);
    if (ctRes.ok) {
        prof.compiled_craft_time = std::move(ctRes.expr);
    }

    cenv.context = expr::ExprContext::RecipePortFormula;
    auto inRes = expr::compile(prof.input_amount_expr, cenv, expr::ExpectedType::Number);
    if (inRes.ok) {
        prof.compiled_input_amount = std::move(inRes.expr);
    }
    auto outRes = expr::compile(prof.output_amount_expr, cenv, expr::ExpectedType::Number);
    if (outRes.ok) {
        prof.compiled_output_amount = std::move(outRes.expr);
    }

    pkg.profile_index["v3_compat"] = pkg.profiles.size();
    pkg.profiles.push_back(std::move(prof));
}

void upsertResource(
    GamePackage& pkg,
    std::string id,
    std::string name) {
    if (auto* existing = pkg.findResourceMut(id)) {
        if (!name.empty()) existing->name = std::move(name);
        pkg.base_eval_env.resources[id] = expr::ResourceEvalData{existing->tag_set, existing->attrs};
        return;
    }
    Resource r;
    r.id = id;
    r.name = name.empty() ? id : std::move(name);
    pkg.base_eval_env.resources[id] = expr::ResourceEvalData{r.tag_set, r.attrs};
    pkg.resource_index[id] = pkg.resources.size();
    pkg.resources.push_back(std::move(r));
}

void upsertMachine(
    GamePackage& pkg,
    std::string id,
    std::string name,
    double speed,
    std::string profile,
    std::vector<std::string> categories) {
    if (profile.empty()) {
        profile = "default";
    }
    if (profile == "default") {
        ensureBuiltInDefaultProfile(pkg);
    } else if (profile == "v3_compat") {
        ensureV3CompatProfile(pkg);
    }
    if (auto* existing = pkg.findMachineMut(id)) {
        if (!name.empty()) existing->name = std::move(name);
        existing->speed = speed;
        existing->profile = std::move(profile);
        existing->categories = std::move(categories);
        return;
    }
    Machine m;
    m.id = id;
    m.name = name.empty() ? id : std::move(name);
    m.speed = speed;
    m.profile = std::move(profile);
    m.categories = std::move(categories);
    pkg.machine_index[id] = pkg.machines.size();
    pkg.machines.push_back(std::move(m));
}

void upsertRecipe(
    GamePackage& pkg,
    std::string id,
    std::string name,
    double timeSeconds,
    std::vector<std::string> machines,
    const std::vector<std::pair<std::string, double>>& inputs,
    const std::vector<std::pair<std::string, double>>& outputs) {
    ensureBuiltInDefaultProfile(pkg);

    Recipe r;
    r.id = id;
    r.name = name.empty() ? id : std::move(name);
    r.time_raw = timeSeconds;
    r.time_seconds = (pkg.units.recipe_time == RecipeTimeUnit::Ticks && pkg.units.ticks_per_second > 0.0)
        ? (timeSeconds / pkg.units.ticks_per_second)
        : timeSeconds;
    r.explicit_machines = machines;
    r.compatible_machine_ids = std::move(machines);

    for (size_t i = 0; i < inputs.size(); ++i) {
        if (pkg.findResource(inputs[i].first) == nullptr) {
            upsertResource(pkg, inputs[i].first);
        }
        RecipePort rp;
        rp.dir = "in";
        rp.index = i;
        rp.slot_key = "in:" + std::to_string(i);
        rp.res = inputs[i].first;
        rp.amount = inputs[i].second;
        rp.chance = 1.0;
        r.input_items_total += rp.amount;
        r.in.push_back(std::move(rp));
    }

    for (size_t i = 0; i < outputs.size(); ++i) {
        if (pkg.findResource(outputs[i].first) == nullptr) {
            upsertResource(pkg, outputs[i].first);
        }
        RecipePort rp;
        rp.dir = "out";
        rp.index = i;
        rp.slot_key = "out:" + std::to_string(i);
        rp.res = outputs[i].first;
        rp.amount = outputs[i].second;
        rp.chance = 1.0;
        r.output_items_total += rp.amount;
        r.out.push_back(std::move(rp));
    }

    for (const auto& mid : r.compatible_machine_ids) {
        const Machine* m = pkg.findMachine(mid);
        std::string profId = (m != nullptr && !m->profile.empty()) ? m->profile : "default";
        if (std::find(r.compatible_profile_ids.begin(), r.compatible_profile_ids.end(), profId) ==
            r.compatible_profile_ids.end()) {
            r.compatible_profile_ids.push_back(profId);
        }
        CompiledRecipeProfile crp;
        crp.in_ports.resize(r.in.size());
        crp.out_ports.resize(r.out.size());
        r.compiled_by_profile[profId] = std::move(crp);
    }

    if (r.compiled_by_profile.empty()) {
        r.compatible_profile_ids.push_back("default");
        CompiledRecipeProfile crp;
        crp.in_ports.resize(r.in.size());
        crp.out_ports.resize(r.out.size());
        r.compiled_by_profile["default"] = std::move(crp);
    }

    if (auto* existing = pkg.findRecipeMut(id)) {
        *existing = std::move(r);
        return;
    }
    pkg.recipe_index[id] = pkg.recipes.size();
    pkg.recipes.push_back(std::move(r));
}

} // namespace gamedata
