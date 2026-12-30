#include "core/data/GameDataLoader.h"
#include "core/data/GameDataLoaderInternal.h"

#include "core/expr/ExprCompiler.h"
#include "core/expr/ExprDiagnostic.h"
#include "core/expr/ExprEvaluator.h"

#include <absl/log/log.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <fstream>
#include <iomanip>
#include <limits>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace gamedata {
namespace loader_detail {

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


namespace {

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


} // namespace

bool PackageLoader::loadFromManifestText(std::string_view manifest_text, const std::string& manifest_rel_name) {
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

void PackageLoader::addFatal(
    std::string rule_id,
    std::string file,
    std::string json_pointer,
    std::string message,
    size_t line,
    size_t col,
    std::string subject) {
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


std::string PackageLoader::currentEntityString() const {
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

void PackageLoader::setCause(std::string& out_cause, std::string cause) {
    if (out_cause.empty() && !cause.empty()) {
        out_cause = std::move(cause);
    }
}

size_t PackageLoader::recordLoadedFile(const std::string& rel_path, uint64_t bytes) {
    auto it = m_loadedFileIndex.find(rel_path);
    if (it != m_loadedFileIndex.end()) {
        return it->second;
    }
    const size_t idx = m_report.loaded_files.size();
    m_loadedFileIndex.emplace(rel_path, idx);
    m_report.loaded_files.push_back(LoadedFileInfo{rel_path, bytes, 0});
    return idx;
}

void PackageLoader::incrementFileRecipes(const std::string& rel_path) {
    auto it = m_loadedFileIndex.find(rel_path);
    if (it != m_loadedFileIndex.end()) {
        ++m_report.loaded_files[it->second].recipes;
    }
}

std::string PackageLoader::resolveDropRoot(const std::string& entity_key) const {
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

void PackageLoader::recordCascadeDrop(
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

std::string PackageLoader::compileErrorSubject(const expr::CompileError& cerr) {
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

std::string PackageLoader::formatDiagnostic(const LoadDiagnostic& d) {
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

void PackageLoader::addError(
    std::string rule_id,
    std::string file,
    std::string json_pointer,
    std::string message,
    size_t line,
    size_t col,
    std::string subject) {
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

void PackageLoader::addCompileError(
    const expr::CompileError& cerr,
    std::string file,
    std::string json_pointer,
    std::string override_rule_id,
    std::string suffix_msg) {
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

void PackageLoader::addWarning(
    std::string rule_id,
    std::string file,
    std::string json_pointer,
    std::string message,
    std::string subject,
    std::string_view waiver_target) {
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

void PackageLoader::markDropped(const std::string& kind, const std::string& id) {
    if (!id.empty()) {
        addUnique(m_report.dropped[kind], id);
    }
}

std::string PackageLoader::formatUnknownFieldMessage(
    std::string_view key,
    std::span<const std::string> allowed_keys) {
    std::string msg = "unknown field '" + std::string(key) + "'";
    auto sug = expr::findBestSuggestion(key, allowed_keys, &m_suggestionBudget);
    if (sug.has_value()) {
        msg += " (did you mean '" + *sug + "'?)";
    }
    return msg;
}

bool PackageLoader::checkAllowedKeys(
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
std::optional<std::string> PackageLoader::findSecondaryCompileCause(const expr::CompileError& err) const {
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
std::optional<std::string> PackageLoader::findFailedEntityCause(const expr::CompiledExpr& comp) const {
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

void PackageLoader::recordExprUsage(const expr::CompiledExpr& comp, bool in_resource_expr) {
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

bool PackageLoader::pathEscapesRoot(const std::filesystem::path& rel_path) {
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

bool PackageLoader::iconRootEscapesGameDir(const std::filesystem::path& rel_path) {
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

void PackageLoader::processDuplicateKeysFromSax(
    const std::string& file,
    const std::vector<DuplicateKeyInfo>& dup_keys) {
    for (const auto& dk : dup_keys) {
        addError(
            "V-ID-2", file, dk.json_pointer,
            "duplicate key '" + dk.key + "' in JSON object (keeping first definition)");
    }
}

bool PackageLoader::collectTopLevelSections(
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

bool PackageLoader::runStage0(std::string_view manifest_text, const std::string& manifest_rel_name) {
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

void PackageLoader::collectPendingShardsForInclude(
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

void PackageLoader::loadSingleShardFile(const std::string& rel_name, const std::filesystem::path& full_path) {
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

void PackageLoader::loadSingleShardText(const std::string& rel_name, std::string_view text) {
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
// Stage 9: Unused Entity Warnings (V-W-2) & Base EvalEnv (§2.9 item 5)
// ========================================================================

void PackageLoader::runStage9() {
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

    // Build immutable PackEvalIndex & bind dense AST/entity slots for zero-alloc Stage C evaluation.
    auto packIdx = std::make_shared<expr::PackEvalIndex>();

    auto indexAttrMap = [&](const std::string& kindKey,
                            std::unordered_map<std::string, int32_t>& outIdxMap,
                            std::vector<expr::FastVal>& outDefaults) {
        auto kit = m_pkg.attributes.find(kindKey);
        if (kit == m_pkg.attributes.end()) return;
        outDefaults.reserve(kit->second.size());
        for (const auto& [ak, decl] : kit->second) {
            const int32_t id = static_cast<int32_t>(outDefaults.size());
            outIdxMap[ak] = id;
            outDefaults.push_back(packIdx->toFastVal(decl.default_value));
        }
    };

    indexAttrMap("machine", packIdx->machine_attr_index, packIdx->machine_attr_defaults);
    indexAttrMap("recipe", packIdx->recipe_attr_index, packIdx->recipe_attr_defaults);
    indexAttrMap("port", packIdx->port_attr_index, packIdx->port_attr_defaults);
    indexAttrMap("resource", packIdx->resource_attr_index, packIdx->resource_attr_defaults);

    for (const auto& [ak, ev] : m_pkg.game.attrs) {
        const int32_t id = static_cast<int32_t>(packIdx->game_attrs.size());
        packIdx->game_attr_index[ak] = id;
        packIdx->game_attrs.push_back(packIdx->toFastVal(ev));
    }

    packIdx->option_sets.reserve(m_pkg.option_sets.size());
    for (const auto& oset : m_pkg.option_sets) {
        expr::PackEvalIndex::IndexedOptionSet ios;
        ios.id = oset.id;
        ios.option_keys.reserve(oset.options.size());
        for (size_t oi = 0; oi < oset.options.size(); ++oi) {
            ios.option_keys.push_back(oset.options[oi].key);
            ios.key_to_opt_idx[oset.options[oi].key] = static_cast<int32_t>(oi);
        }
        ios.num_attrs = oset.attrs.size();
        ios.attr_defaults.reserve(ios.num_attrs);
        for (const auto& [ak, adecl] : oset.attrs) {
            const int32_t aid = static_cast<int32_t>(ios.attr_defaults.size());
            ios.attr_name_to_idx[ak] = aid;
            ios.attr_defaults.push_back(packIdx->toFastVal(adecl.default_value));
        }
        ios.flat_attrs.resize(oset.options.size() * ios.num_attrs);
        for (size_t oi = 0; oi < oset.options.size(); ++oi) {
            const size_t base = oi * ios.num_attrs;
            for (size_t ai = 0; ai < ios.num_attrs; ++ai) {
                ios.flat_attrs[base + ai] = ios.attr_defaults[ai];
            }
            for (const auto& [ak, aval] : oset.options[oi].attrs) {
                auto ait = ios.attr_name_to_idx.find(ak);
                if (ait != ios.attr_name_to_idx.end()) {
                    ios.flat_attrs[base + static_cast<size_t>(ait->second)] = packIdx->toFastVal(aval);
                }
            }
        }
        const int32_t setIdx = static_cast<int32_t>(packIdx->option_sets.size());
        packIdx->option_set_index[ios.id] = setIdx;
        packIdx->option_sets.push_back(std::move(ios));
    }

    packIdx->resource_ids.reserve(m_pkg.resources.size());
    packIdx->resource_tags.reserve(m_pkg.resources.size());
    packIdx->resource_fast_attrs.reserve(m_pkg.resources.size());
    for (size_t ri = 0; ri < m_pkg.resources.size(); ++ri) {
        const auto& res = m_pkg.resources[ri];
        packIdx->resource_id_index[res.id] = static_cast<int32_t>(ri);
        packIdx->resource_ids.push_back(res.id);
        packIdx->resource_tags.push_back(res.tag_set);
        std::vector<expr::FastVal> rattrs;
        if (!res.attrs.empty()) {
            rattrs.reserve(res.attrs.size());
            for (const auto& [ak, aval] : res.attrs) {
                auto ait = packIdx->resource_attr_index.find(ak);
                if (ait != packIdx->resource_attr_index.end() && ait->second < 65535) {
                    expr::FastVal fv = packIdx->toFastVal(aval);
                    fv.attr_id = static_cast<uint16_t>(ait->second);
                    rattrs.push_back(fv);
                }
            }
        }
        packIdx->resource_fast_attrs.push_back(std::move(rattrs));
    }

    for (const auto& tbl : m_pkg.tables) {
        if (tbl.kind == expr::TableKind::Array) {
            const int32_t tid = static_cast<int32_t>(packIdx->array_tables.size());
            packIdx->array_table_index[tbl.id] = tid;
            packIdx->array_tables.push_back(tbl.array_values);
        } else {
            const int32_t tid = static_cast<int32_t>(packIdx->object_tables.size());
            packIdx->object_table_index[tbl.id] = tid;
            packIdx->object_tables.push_back(tbl.object_values);
        }
    }

    for (size_t pi = 0; pi < m_pkg.parameters.size(); ++pi) {
        packIdx->param_index[m_pkg.parameters[pi].id] = static_cast<int32_t>(pi);
    }
    for (size_t gi = 0; gi < m_pkg.globals.size(); ++gi) {
        packIdx->global_index[m_pkg.globals[gi].id] = static_cast<int32_t>(gi);
    }

    auto bindCompiled = [&](expr::CompiledExpr& cexpr,
                            const std::unordered_map<std::string, int32_t>* letIdxMap) {
        if (cexpr.isValid()) {
            expr::bindAstSlots(cexpr, *packIdx, letIdxMap);
        }
    };
    auto bindBool = [&](BoolOrExpr& be,
                        const std::unordered_map<std::string, int32_t>* letIdxMap) {
        if (be.is_present && !be.is_literal) bindCompiled(be.compiled_expr, letIdxMap);
    };
    auto bindScalar = [&](ScalarOrExpr& se,
                          const std::unordered_map<std::string, int32_t>* letIdxMap) {
        if (se.is_present && !se.is_literal) bindCompiled(se.compiled_expr, letIdxMap);
    };

    auto populateParamPreIndex = [&](ParameterDef& pdef) {
        bindBool(pdef.visible_if, nullptr);
        bindScalar(pdef.min, nullptr);
        bindScalar(pdef.max, nullptr);
        bindScalar(pdef.count, nullptr);
        bindBool(pdef.allowed_if, nullptr);

        pdef.candidate_res_indices.clear();
        pdef.candidate_res_indices.reserve(pdef.candidate_resources.size());
        for (const auto& cr : pdef.candidate_resources) {
            auto rit = packIdx->resource_id_index.find(cr);
            pdef.candidate_res_indices.push_back(
                rit != packIdx->resource_id_index.end() ? rit->second : -1);
        }

        if (!pdef.option_set.empty()) {
            auto sit = packIdx->option_set_index.find(pdef.option_set);
            if (sit != packIdx->option_set_index.end()) {
                pdef.option_set_idx = sit->second;
            }
        }
        if (pdef.type == ParameterType::Enum && pdef.option_set_idx >= 0) {
            const auto& os = packIdx->option_sets[static_cast<size_t>(pdef.option_set_idx)];
            if (pdef.has_default && pdef.default_value.isString()) {
                auto oit = os.key_to_opt_idx.find(pdef.default_value.asString());
                if (oit != os.key_to_opt_idx.end()) pdef.default_option_idx = oit->second;
            }
        } else if (pdef.type == ParameterType::ResourceChoice) {
            if (pdef.has_default && pdef.default_value.isString()) {
                auto rit = packIdx->resource_id_index.find(pdef.default_value.asString());
                if (rit != packIdx->resource_id_index.end()) pdef.default_resource_idx = rit->second;
            }
        }

        // Precompute hidden default values for zero-alloc Step 1 hidden bindings
        pdef.has_hidden_default = true;
        switch (pdef.type) {
            case ParameterType::Number: {
                const double v = (pdef.has_default && pdef.default_value.isNumber())
                    ? expr::normalizeZero(pdef.default_value.asNumber())
                    : 0.0;
                pdef.hidden_default_param = ParamValue::number(v);
                pdef.hidden_default_fast = expr::FastVal::number(v);
                break;
            }
            case ParameterType::Int: {
                const double v = (pdef.has_default && pdef.default_value.isNumber())
                    ? expr::normalizeZero(std::round(pdef.default_value.asNumber()))
                    : 0.0;
                pdef.hidden_default_param = ParamValue::number(v);
                pdef.hidden_default_fast = expr::FastVal::number(v);
                break;
            }
            case ParameterType::Bool: {
                const bool v = (pdef.has_default && pdef.default_value.isBool())
                    ? pdef.default_value.asBool()
                    : false;
                pdef.hidden_default_param = ParamValue::boolean(v);
                pdef.hidden_default_fast = expr::FastVal::boolean(v);
                break;
            }
            case ParameterType::Enum: {
                int32_t optIdx = -1;
                if (pdef.has_default) {
                    if (pdef.default_value.isNull()) {
                        pdef.hidden_default_param = ParamValue::null();
                    } else if (pdef.default_value.isString()) {
                        pdef.hidden_default_param = ParamValue::string(pdef.default_value.asString());
                        optIdx = pdef.default_option_idx;
                    } else {
                        pdef.hidden_default_param = ParamValue::null();
                    }
                } else if (pdef.allow_none) {
                    pdef.hidden_default_param = ParamValue::null();
                } else if (pdef.option_set_idx >= 0) {
                    const auto& os = packIdx->option_sets[static_cast<size_t>(pdef.option_set_idx)];
                    if (!os.option_keys.empty()) {
                        pdef.hidden_default_param = ParamValue::string(os.option_keys.front());
                        optIdx = 0;
                    } else {
                        pdef.hidden_default_param = ParamValue::null();
                    }
                } else {
                    pdef.hidden_default_param = ParamValue::null();
                }
                pdef.hidden_default_fast = expr::FastVal::indexedOption(pdef.option_set_idx, optIdx);
                break;
            }
            case ParameterType::ResourceChoice: {
                int32_t resIdx = -1;
                if (pdef.has_default) {
                    if (pdef.default_value.isNull()) {
                        pdef.hidden_default_param = ParamValue::null();
                    } else if (pdef.default_value.isString()) {
                        pdef.hidden_default_param = ParamValue::string(pdef.default_value.asString());
                        resIdx = pdef.default_resource_idx;
                    } else {
                        pdef.hidden_default_param = ParamValue::null();
                    }
                } else if (pdef.allow_none) {
                    pdef.hidden_default_param = ParamValue::null();
                } else if (!pdef.candidate_resources.empty()) {
                    pdef.hidden_default_param = ParamValue::string(pdef.candidate_resources.front());
                    resIdx = pdef.candidate_res_indices.front();
                } else {
                    pdef.hidden_default_param = ParamValue::null();
                }
                pdef.hidden_default_fast = expr::FastVal::indexedResource(resIdx);
                break;
            }
            case ParameterType::Slots:
                pdef.has_hidden_default = false;
                break;
        }
    };

    for (auto& pdef : m_pkg.parameters) {
        populateParamPreIndex(pdef);
    }
    for (auto& gdef : m_pkg.globals) {
        populateParamPreIndex(gdef);
    }

    for (auto& mach : m_pkg.machines) {
        bindBool(mach.visible_if, nullptr);
        mach.fast_attrs = packIdx->machine_attr_defaults;
        for (const auto& [ak, aval] : mach.attrs) {
            auto ait = packIdx->machine_attr_index.find(ak);
            if (ait != packIdx->machine_attr_index.end()) {
                mach.fast_attrs[static_cast<size_t>(ait->second)] = packIdx->toFastVal(aval);
            }
        }
    }

    for (auto& prof : m_pkg.profiles) {
        bindBool(prof.visible_if, nullptr);
        bindBool(prof.recipe_visible_if, nullptr);

        prof.resolved_param_indices.clear();
        prof.param_is_port_bound.clear();
        prof.resolved_param_indices.reserve(prof.params.size());
        prof.param_is_port_bound.reserve(prof.params.size());
        for (const auto& pid : prof.params) {
            auto pit = packIdx->param_index.find(pid);
            if (pit != packIdx->param_index.end()) {
                prof.resolved_param_indices.push_back(static_cast<uint32_t>(pit->second));
                prof.param_is_port_bound.push_back(
                    (m_pkg.parameters[static_cast<size_t>(pit->second)].type == ParameterType::ResourceChoice &&
                     m_pkg.parameters[static_cast<size_t>(pit->second)].is_port_bound)
                        ? 1
                        : 0);
            } else {
                prof.resolved_param_indices.push_back(UINT32_MAX);
                prof.param_is_port_bound.push_back(0);
            }
        }

        std::unordered_map<std::string, int32_t> letIdxMap;
        prof.ordered_compiled_lets.clear();
        prof.ordered_compiled_lets.reserve(prof.let_evaluation_order.size());
        for (size_t li = 0; li < prof.let_evaluation_order.size(); ++li) {
            const std::string& lname = prof.let_evaluation_order[li];
            letIdxMap[lname] = static_cast<int32_t>(li);
            auto lit = prof.compiled_lets.find(lname);
            prof.ordered_compiled_lets.push_back(lit != prof.compiled_lets.end() ? &lit->second : nullptr);
        }
        for (auto& [_, cexpr] : prof.compiled_lets) {
            bindCompiled(cexpr, &letIdxMap);
        }
        for (auto& req : prof.requires_rules) {
            bindCompiled(req.compiled_expr, &letIdxMap);
        }
        bindCompiled(prof.compiled_craft_time, &letIdxMap);
        bindCompiled(prof.compiled_input_amount, &letIdxMap);
        bindCompiled(prof.compiled_output_amount, &letIdxMap);
        bindBool(prof.port_enabled, &letIdxMap);
        bindBool(prof.input_enabled, &letIdxMap);
        bindBool(prof.output_enabled, &letIdxMap);

        prof.extra_port_res_idx.clear();
        prof.extra_port_param_idx.clear();
        prof.extra_port_res_idx.reserve(prof.extra_ports.size());
        prof.extra_port_param_idx.reserve(prof.extra_ports.size());
        for (auto& ep : prof.extra_ports) {
            bindBool(ep.enabled, &letIdxMap);
            bindCompiled(ep.compiled_amount, &letIdxMap);
            bindCompiled(ep.compiled_resource_expr, &letIdxMap);
            int32_t ridx = -1;
            if (ep.resource.has_value()) {
                auto rit = packIdx->resource_id_index.find(*ep.resource);
                if (rit != packIdx->resource_id_index.end()) ridx = rit->second;
            }
            prof.extra_port_res_idx.push_back(ridx);
            int32_t pidx = -1;
            if (ep.resource_param.has_value()) {
                auto pit = packIdx->param_index.find(*ep.resource_param);
                if (pit != packIdx->param_index.end()) pidx = pit->second;
            }
            prof.extra_port_param_idx.push_back(pidx);
        }

        prof.ordered_metrics.clear();
        prof.ordered_linear_metrics.clear();
        prof.ordered_metrics.reserve(prof.metric_order.size());
        for (const auto& mid : prof.metric_order) {
            auto mit = prof.metrics.find(mid);
            if (mit == prof.metrics.end()) continue;
            auto gmit = m_pkg.metric_index.find(mid);
            mit->second.metric_idx = (gmit != m_pkg.metric_index.end())
                ? static_cast<uint32_t>(gmit->second)
                : UINT32_MAX;
            bindBool(mit->second.enabled, &letIdxMap);
            bindCompiled(mit->second.compiled_expr, &letIdxMap);
            prof.ordered_metrics.push_back(&mit->second);
            if (mit->second.form == MetricFormKind::PerMachine ||
                mit->second.form == MetricFormKind::PerCraft) {
                prof.ordered_linear_metrics.push_back(&mit->second);
            }
        }
        for (auto& ib : prof.icon_badges) {
            bindBool(ib.visible_if, &letIdxMap);
        }
        for (auto& hb : prof.node_view.header_badges) {
            bindBool(hb.visible_if, &letIdxMap);
            bindCompiled(hb.compiled_expr, &letIdxMap);
        }
        for (auto& row : prof.node_view.rows) {
            bindBool(row.visible_if, &letIdxMap);
            bindCompiled(row.compiled_expr, &letIdxMap);
        }
    }

    auto populatePortFast = [&](RecipePort& p, bool& outHasResParam) {
        if (p.res.has_value()) {
            auto rit = packIdx->resource_id_index.find(*p.res);
            if (rit != packIdx->resource_id_index.end()) p.resolved_res_idx = rit->second;
        }
        if (p.resource_param.has_value()) {
            outHasResParam = true;
            auto pit = packIdx->param_index.find(*p.resource_param);
            if (pit != packIdx->param_index.end()) p.resource_param_idx = pit->second;
        }
        p.fast_attrs.clear();
        if (!p.attrs.empty()) {
            p.fast_attrs.reserve(p.attrs.size());
            for (const auto& [ak, aval] : p.attrs) {
                auto ait = packIdx->port_attr_index.find(ak);
                if (ait != packIdx->port_attr_index.end() && ait->second < 65535) {
                    expr::FastVal fv = packIdx->toFastVal(aval);
                    fv.attr_id = static_cast<uint16_t>(ait->second);
                    p.fast_attrs.push_back(fv);
                }
            }
        }
    };

    for (auto& rec : m_pkg.recipes) {
        bindBool(rec.visible_if, nullptr);
        rec.has_any_resource_param = false;
        for (auto& p : rec.in) populatePortFast(p, rec.has_any_resource_param);
        for (auto& p : rec.out) populatePortFast(p, rec.has_any_resource_param);
        rec.fast_attrs.clear();
        if (!rec.attrs.empty()) {
            rec.fast_attrs.reserve(rec.attrs.size());
            for (const auto& [ak, aval] : rec.attrs) {
                auto ait = packIdx->recipe_attr_index.find(ak);
                if (ait != packIdx->recipe_attr_index.end() && ait->second < 65535) {
                    expr::FastVal fv = packIdx->toFastVal(aval);
                    fv.attr_id = static_cast<uint16_t>(ait->second);
                    rec.fast_attrs.push_back(fv);
                }
            }
        }
        for (auto& [profId, crp] : rec.compiled_by_profile) {
            const Profile* prof = m_pkg.findProfile(profId);
            std::unordered_map<std::string, int32_t> letIdxMap;
            const auto& letOrder = crp.has_let_overrides
                ? crp.let_evaluation_order
                : (prof != nullptr ? prof->let_evaluation_order : crp.let_evaluation_order);
            for (size_t li = 0; li < letOrder.size(); ++li) {
                letIdxMap[letOrder[li]] = static_cast<int32_t>(li);
            }
            for (auto& [_, cexpr] : crp.compiled_lets) {
                bindCompiled(cexpr, &letIdxMap);
            }
            for (auto& req : crp.extra_requires) {
                bindCompiled(req.compiled_expr, &letIdxMap);
            }
            if (crp.craft_time_override.has_value()) bindCompiled(*crp.craft_time_override, &letIdxMap);
            if (crp.input_amount_override.has_value()) bindCompiled(*crp.input_amount_override, &letIdxMap);
            if (crp.output_amount_override.has_value()) bindCompiled(*crp.output_amount_override, &letIdxMap);
            bindBool(crp.port_enabled_override, &letIdxMap);
            bindBool(crp.input_enabled_override, &letIdxMap);
            bindBool(crp.output_enabled_override, &letIdxMap);
            for (auto& cp : crp.in_ports) {
                if (cp.has_resource_expr) bindCompiled(cp.compiled_resource_expr, &letIdxMap);
                bindBool(cp.compiled_enabled, &letIdxMap);
                if (cp.has_amount_expr) bindCompiled(cp.compiled_amount_expr, &letIdxMap);
            }
            for (auto& cp : crp.out_ports) {
                if (cp.has_resource_expr) bindCompiled(cp.compiled_resource_expr, &letIdxMap);
                bindBool(cp.compiled_enabled, &letIdxMap);
                if (cp.has_amount_expr) bindCompiled(cp.compiled_amount_expr, &letIdxMap);
            }
            for (auto& [mid, mentry] : crp.metric_overrides) {
                auto gmit = m_pkg.metric_index.find(mid);
                mentry.metric_idx = (gmit != m_pkg.metric_index.end())
                    ? static_cast<uint32_t>(gmit->second)
                    : UINT32_MAX;
                bindBool(mentry.enabled, &letIdxMap);
                bindCompiled(mentry.compiled_expr, &letIdxMap);
            }
        }
    }

    for (auto& tab : m_pkg.recipe_picker.tabs.custom_tabs) {
        bindCompiled(tab.compiled_match, nullptr);
    }
    for (auto& flt : m_pkg.recipe_picker.filters) {
        bindCompiled(flt.compiled_match, nullptr);
    }
    for (auto& rm : m_pkg.recipe_picker.row_meta) {
        bindBool(rm.visible_if, nullptr);
        bindCompiled(rm.compiled_expr, nullptr);
    }
    for (auto& srt : m_pkg.recipe_picker.sorts) {
        bindCompiled(srt.compiled_expr, nullptr);
    }

    env.pack_index = packIdx.get();
    env.owned_pack_index = std::move(packIdx);
}

} // namespace loader_detail

using loader_detail::PackageLoader;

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
