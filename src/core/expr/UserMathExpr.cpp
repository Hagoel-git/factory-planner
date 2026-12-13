#include "core/expr/UserMathExpr.h"

#include "core/expr/ExprCompiler.h"
#include "core/expr/ExprEvaluator.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>

namespace expr {

namespace {

bool isAsciiSpace(char c) {
    return std::isspace(static_cast<unsigned char>(c)) != 0;
}

bool isAsciiDigit(char c) {
    return std::isdigit(static_cast<unsigned char>(c)) != 0;
}

bool isAsciiAlpha(char c) {
    return std::isalpha(static_cast<unsigned char>(c)) != 0;
}

bool isIdentChar(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_';
}

bool isPlainDecimalLiteral(std::string_view trimmed) {
    if (trimmed.empty()) {
        return false;
    }
    size_t i = 0;
    if (trimmed[i] == '-') {
        ++i;
        if (i >= trimmed.size()) {
            return false;
        }
    }
    bool hasIntDigits = false;
    while (i < trimmed.size() && isAsciiDigit(trimmed[i])) {
        hasIntDigits = true;
        ++i;
    }
    bool hasFracDigits = false;
    if (i < trimmed.size() && trimmed[i] == '.') {
        ++i;
        while (i < trimmed.size() && isAsciiDigit(trimmed[i])) {
            hasFracDigits = true;
            ++i;
        }
        if (!hasFracDigits) {
            return false;
        }
    }
    return (hasIntDigits || hasFracDigits) && i == trimmed.size();
}

// Detects commas used as decimal separators outside function call argument lists
// (e.g. "1,5", "1,5 * 2", "(1,5 + 2)").
bool hasDisallowedComma(std::string_view s) {
    std::vector<bool> parenIsCall;
    char prevNonSpace = '\0';
    for (size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (isAsciiSpace(c)) {
            continue;
        }
        if (c == '(') {
            parenIsCall.push_back(isIdentChar(prevNonSpace));
        } else if (c == ')') {
            if (!parenIsCall.empty()) {
                parenIsCall.pop_back();
            }
        } else if (c == ',') {
            if (parenIsCall.empty() || !parenIsCall.back()) {
                return true;
            }
        }
        prevNonSpace = c;
    }
    return false;
}

bool hasTightDigitCommaDigit(std::string_view s) {
    for (size_t i = 1; i + 1 < s.size(); ++i) {
        if (s[i] == ',' && isAsciiDigit(s[i - 1]) && isAsciiDigit(s[i + 1])) {
            return true;
        }
    }
    return false;
}

std::optional<int> matchSiSuffixPrefixIndex(std::string_view rawSuffix, numfmt::SiFamily family) {
    if (rawSuffix.empty() || rawSuffix.size() > 2) {
        return std::nullopt;
    }
    char c0 = static_cast<char>(std::tolower(static_cast<unsigned char>(rawSuffix[0])));
    const char baseChar = (family == numfmt::SiFamily::Power) ? 'w' : 'j';

    if (rawSuffix.size() == 1) {
        if (c0 == baseChar) return 0;
        if (c0 == 'k') return 1;
        if (c0 == 'm') return 2;
        if (c0 == 'g') return 3;
        if (c0 == 't') return 4;
        return std::nullopt;
    }

    char c1 = static_cast<char>(std::tolower(static_cast<unsigned char>(rawSuffix[1])));
    if (c1 != baseChar) {
        return std::nullopt;
    }
    if (c0 == 'k') return 1;
    if (c0 == 'm') return 2;
    if (c0 == 'g') return 3;
    if (c0 == 't') return 4;
    return std::nullopt;
}

// Normalizes leading decimal points (".5" -> "0.5"), benign unary "+" ("+5" -> "5"),
// and expands SI unit suffixes when `siUnit` is set.
std::string preprocessUserMath(std::string_view input,
                               const std::optional<numfmt::SiUnitSpec>& siUnit,
                               bool& outUsedSiSuffix) {
    outUsedSiSuffix = false;

    // Pass 1: Normalize leading decimal points (".5" -> "0.5") and unary "+".
    std::string pass1;
    pass1.reserve(input.size() + 8);
    char prevSig = '\0';
    for (size_t i = 0; i < input.size(); ++i) {
        const char c = input[i];
        if (c == '.' && i + 1 < input.size() && isAsciiDigit(input[i + 1])) {
            if (!isAsciiDigit(prevSig) && !isIdentChar(prevSig) && prevSig != ')') {
                pass1.push_back('0');
            }
            pass1.push_back('.');
            prevSig = '.';
            continue;
        }
        if (c == '+') {
            const bool isExponentSign =
                !pass1.empty() && (pass1.back() == 'e' || pass1.back() == 'E');
            const bool isUnaryPosition =
                !isExponentSign &&
                (prevSig == '\0' || prevSig == '(' || prevSig == ',' ||
                 prevSig == '+' || prevSig == '-' || prevSig == '*' ||
                 prevSig == '/' || prevSig == '%' || prevSig == '^');
            if (isUnaryPosition) {
                size_t j = i + 1;
                while (j < input.size() && isAsciiSpace(input[j])) {
                    ++j;
                }
                if (j < input.size() &&
                    (isAsciiDigit(input[j]) || input[j] == '.' || input[j] == '(' ||
                     input[j] == '-' || isAsciiAlpha(input[j]))) {
                    continue; // Drop redundant unary '+'
                }
            }
        }
        pass1.push_back(c);
        if (!isAsciiSpace(c)) {
            prevSig = c;
        }
    }

    if (!siUnit.has_value()) {
        return pass1;
    }

    // Pass 2: Expand SI suffixes attached to number literals or parenthesized subexpressions.
    std::string out;
    out.reserve(pass1.size() + 16);
    std::vector<size_t> openParenPositions;

    auto tryConsumeSiSuffix = [&](size_t pos, size_t& outAfterSuffix, double& outScaleRatio) -> bool {
        size_t j = pos;
        while (j < pass1.size() && (pass1[j] == ' ' || pass1[j] == '\t')) {
            ++j;
        }
        if (j >= pass1.size() || !isAsciiAlpha(pass1[j])) {
            return false;
        }
        const size_t sufStart = j;
        while (j < pass1.size() && isIdentChar(pass1[j])) {
            ++j;
        }
        // Do not match if immediately followed by '(' (a function call) or '.' (member access).
        size_t k = j;
        while (k < pass1.size() && isAsciiSpace(pass1[k])) {
            ++k;
        }
        if (k < pass1.size() && (pass1[k] == '(' || pass1[k] == '.')) {
            return false;
        }
        const std::string_view suf(pass1.data() + sufStart, j - sufStart);
        auto targetIdx = matchSiSuffixPrefixIndex(suf, siUnit->family);
        if (!targetIdx.has_value()) {
            return false;
        }
        outScaleRatio = numfmt::siScaleFactor(*targetIdx) / numfmt::siScaleFactor(siUnit->prefixIndex);
        outAfterSuffix = j;
        return true;
    };

    size_t i = 0;
    while (i < pass1.size()) {
        const char c = pass1[i];
        if (isAsciiDigit(c)) {
            const size_t numStart = i;
            while (i < pass1.size() && isAsciiDigit(pass1[i])) {
                ++i;
            }
            if (i < pass1.size() && pass1[i] == '.') {
                ++i;
                while (i < pass1.size() && isAsciiDigit(pass1[i])) {
                    ++i;
                }
            }
            if (i < pass1.size() && (pass1[i] == 'e' || pass1[i] == 'E')) {
                size_t expPos = i + 1;
                if (expPos < pass1.size() && (pass1[expPos] == '+' || pass1[expPos] == '-')) {
                    ++expPos;
                }
                if (expPos < pass1.size() && isAsciiDigit(pass1[expPos])) {
                    i = expPos;
                    while (i < pass1.size() && isAsciiDigit(pass1[i])) {
                        ++i;
                    }
                }
            }
            const std::string_view numTok(pass1.data() + numStart, i - numStart);
            size_t afterSuf = i;
            double scaleRatio = 1.0;
            if (tryConsumeSiSuffix(i, afterSuf, scaleRatio)) {
                outUsedSiSuffix = true;
                out.push_back('(');
                out.append(numTok);
                out.push_back('*');
                out.append(formatNumberAsFormula(scaleRatio));
                out.push_back(')');
                i = afterSuf;
            } else {
                out.append(numTok);
            }
            continue;
        }

        if (c == '(') {
            openParenPositions.push_back(out.size());
            out.push_back('(');
            ++i;
            continue;
        }

        if (c == ')') {
            out.push_back(')');
            ++i;
            size_t matchingOpen = std::string::npos;
            if (!openParenPositions.empty()) {
                matchingOpen = openParenPositions.back();
                openParenPositions.pop_back();
            }
            if (matchingOpen != std::string::npos) {
                size_t afterSuf = i;
                double scaleRatio = 1.0;
                if (tryConsumeSiSuffix(i, afterSuf, scaleRatio)) {
                    outUsedSiSuffix = true;
                    // Wrap the parenthesized group as ((...)*scaleRatio)
                    out.insert(matchingOpen, 1, '(');
                    out.push_back('*');
                    out.append(formatNumberAsFormula(scaleRatio));
                    out.push_back(')');
                    i = afterSuf;
                }
            }
            continue;
        }

        // Copy identifiers intact so digits inside identifiers aren't mistaken for numbers.
        if (isAsciiAlpha(c) || c == '_') {
            while (i < pass1.size() && isIdentChar(pass1[i])) {
                out.push_back(pass1[i]);
                ++i;
            }
            continue;
        }

        out.push_back(c);
        ++i;
    }

    return out;
}

bool isSimplePositiveNumber(std::string_view trimmed) {
    if (trimmed.empty() || trimmed.front() == '-') {
        return false;
    }
    return isPlainDecimalLiteral(trimmed);
}

bool isAlreadyFullyWrapped(std::string_view trimmed) {
    if (trimmed.size() < 2 || trimmed.front() != '(' || trimmed.back() != ')') {
        return false;
    }
    int depth = 0;
    for (size_t i = 0; i < trimmed.size(); ++i) {
        if (trimmed[i] == '(') {
            ++depth;
        } else if (trimmed[i] == ')') {
            --depth;
            if (depth == 0 && i + 1 < trimmed.size()) {
                return false;
            }
        }
    }
    return depth == 0;
}

} // namespace

std::string trimMathExpr(std::string_view input) {
    size_t start = 0;
    while (start < input.size() && isAsciiSpace(input[start])) {
        ++start;
    }
    size_t end = input.size();
    while (end > start && isAsciiSpace(input[end - 1])) {
        --end;
    }
    return std::string(input.substr(start, end - start));
}

bool isMathFormula(std::string_view input) {
    const std::string trimmed = trimMathExpr(input);
    if (trimmed.empty()) {
        return false;
    }
    return !isPlainDecimalLiteral(trimmed);
}

std::string formatNumberAsFormula(double value, bool integerMode) {
    if (!std::isfinite(value)) {
        return "0";
    }
    value = normalizeZero(value);

    constexpr double kMaxExactIntDouble = 9007199254740992.0; // 2^53
    if ((integerMode || std::floor(value) == value) &&
        value >= -kMaxExactIntDouble && value <= kMaxExactIntDouble) {
        const int64_t intVal = static_cast<int64_t>(std::llround(value));
        char buf[64];
        auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), intVal);
        if (ec == std::errc()) {
            return std::string(buf, ptr);
        }
    }

    char buf[64];
    auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), value);
    if (ec == std::errc()) {
        return std::string(buf, ptr);
    }
    std::snprintf(buf, sizeof(buf), "%.15g", value);
    return std::string(buf);
}

UserMathEvalResult evalUserMathExpr(std::string_view input, const UserMathOptions& options) {
    UserMathEvalResult out;
    const std::string trimmed = trimMathExpr(input);
    if (trimmed.empty()) {
        out.error = "empty expression";
        return out;
    }

    out.is_formula = !isPlainDecimalLiteral(trimmed);

    if (hasDisallowedComma(trimmed)) {
        out.error = "unexpected ',' — use '.' for decimals";
        return out;
    }

    bool usedSi = false;
    const std::string preprocessed = preprocessUserMath(trimmed, options.si_unit, usedSi);
    if (usedSi) {
        out.is_formula = true;
    }

    CompileEnv compileEnv;
    compileEnv.context = ExprContext::UserMath;
    CompileResult cres = compile(preprocessed, compileEnv, ExpectedType::Number);
    if (!cres.ok) {
        std::string errMsg = cres.error.message;
        if (errMsg.find("requires 1 argument, got 2") != std::string::npos &&
            hasTightDigitCommaDigit(trimmed)) {
            errMsg += " (use '.' for decimals)";
        }
        out.error = std::move(errMsg);
        return out;
    }

    EvalEnv evalEnv;
    EvalResult eres = evaluate(cres.expr, evalEnv);
    if (!eres.ok) {
        out.error = eres.error;
        return out;
    }
    if (!eres.value.isNumber()) {
        out.error = "expression must evaluate to a number";
        return out;
    }

    double val = eres.value.asNumber();
    if (!std::isfinite(val)) {
        out.error = "result is not finite";
        return out;
    }
    val = normalizeZero(val);

    if (!options.allow_negative && val < 0.0) {
        out.error = "value must be >= 0";
        return out;
    }

    if (options.integer_mode) {
        const double rounded = std::round(val);
        if (std::abs(val - rounded) > 1e-9) {
            out.error = "value must be an integer (use floor, ceil, or round)";
            return out;
        }
        val = normalizeZero(rounded);
    }

    constexpr double kBoundTol = 1e-12;
    if (options.min_value.has_value() && val < *options.min_value - kBoundTol) {
        if (options.clamp_to_bounds) {
            val = *options.min_value;
        } else {
            out.error = "value must be >= " + formatNumberAsFormula(*options.min_value, options.integer_mode);
            return out;
        }
    }
    if (options.max_value.has_value() && val > *options.max_value + kBoundTol) {
        if (options.clamp_to_bounds) {
            val = *options.max_value;
        } else {
            out.error = "value must be <= " + formatNumberAsFormula(*options.max_value, options.integer_mode);
            return out;
        }
    }

    if (options.min_value.has_value() && val < *options.min_value) {
        val = *options.min_value;
    }
    if (options.max_value.has_value() && val > *options.max_value) {
        val = *options.max_value;
    }

    out.ok = true;
    out.value = normalizeZero(val);
    return out;
}

std::string rewriteScaledExpr(std::string_view input, double fromMultiplier, double toMultiplier) {
    const std::string trimmed = trimMathExpr(input);
    if (trimmed.empty()) {
        return trimmed;
    }
    if (!std::isfinite(fromMultiplier) || !std::isfinite(toMultiplier) ||
        fromMultiplier <= 0.0 || toMultiplier <= 0.0) {
        return trimmed;
    }
    if (std::abs(fromMultiplier - toMultiplier) <= 1e-12 * std::max(fromMultiplier, toMultiplier)) {
        return trimmed;
    }

    // If the stored input is a plain decimal literal and converts cleanly (e.g. "1" /s -> "60" /min,
    // "120" /min -> "7200" /h, "120" /min -> "2" /s), emit the clean converted number.
    if (!isMathFormula(trimmed)) {
        const auto res = evalUserMathExpr(trimmed);
        if (res.ok) {
            const double converted = normalizeZero(res.value * (toMultiplier / fromMultiplier));
            if (std::isfinite(converted)) {
                const bool multiplying = toMultiplier >= fromMultiplier;
                const double rounded6 = std::round(converted * 1e6) / 1e6;
                if (multiplying || std::abs(converted - rounded6) <= 1e-12 * std::max(1.0, std::abs(converted))) {
                    return formatNumberAsFormula(multiplying ? converted : rounded6);
                }
            }
        }
    }

    // Cancel an exact inverse trailing top-level factor/divisor (e.g. "(7*64+52)/3600" scaled by *3600
    // -> "7*64+52") so round-tripping across rate units never stacks redundant *3600/3600 wrappers.
    const bool multiplying = toMultiplier >= fromMultiplier;
    const double scaleVal = multiplying ? (toMultiplier / fromMultiplier) : (fromMultiplier / toMultiplier);
    const std::string scaleStr = formatNumberAsFormula(scaleVal);
    const char inverseOp = multiplying ? '/' : '*';

    if (trimmed.size() > scaleStr.size() + 1 &&
        trimmed.compare(trimmed.size() - scaleStr.size(), scaleStr.size(), scaleStr) == 0) {
        size_t opPos = trimmed.size() - scaleStr.size();
        while (opPos > 0 && std::isspace(static_cast<unsigned char>(trimmed[opPos - 1]))) {
            --opPos;
        }
        if (opPos > 0 && trimmed[opPos - 1] == inverseOp) {
            std::string prefix = trimMathExpr(std::string_view(trimmed).substr(0, opPos - 1));
            if (!prefix.empty()) {
                // Only safe to strip when prefix has no top-level binary '+' or '-' (and balanced parens)
                int depth = 0;
                bool hasTopLevelAddSub = false;
                bool balanced = true;
                for (size_t i = 0; i < prefix.size(); ++i) {
                    const char ch = prefix[i];
                    if (ch == '(') {
                        ++depth;
                    } else if (ch == ')') {
                        --depth;
                        if (depth < 0) {
                            balanced = false;
                            break;
                        }
                    } else if (depth == 0 && (ch == '+' || ch == '-') && i > 0) {
                        // Ignore exponent sign in scientific notation (e.g. 1e-3)
                        const char prev = prefix[i - 1];
                        if (prev != 'e' && prev != 'E' && prev != '*' && prev != '/' && prev != '^') {
                            hasTopLevelAddSub = true;
                            break;
                        }
                    }
                }
                if (balanced && depth == 0 && !hasTopLevelAddSub) {
                    std::string candidate = isAlreadyFullyWrapped(prefix)
                        ? trimMathExpr(std::string_view(prefix).substr(1, prefix.size() - 2))
                        : prefix;
                    if (!candidate.empty()) {
                        const auto origEval = evalUserMathExpr(trimmed);
                        const auto candEval = evalUserMathExpr(candidate);
                        if (origEval.ok && candEval.ok) {
                            const double expected = origEval.value * (toMultiplier / fromMultiplier);
                            if (std::abs(candEval.value - expected) <= 1e-9 * std::max(1.0, std::abs(expected))) {
                                return candidate;
                            }
                        }
                    }
                }
            }
        }
    }

    // Otherwise preserve the formula explicitly with *factor or /divisor so pressing Enter
    // never silently scales the constraint by 60x or loses user intent.
    std::string wrapped = (isSimplePositiveNumber(trimmed) || isAlreadyFullyWrapped(trimmed))
        ? trimmed
        : ("(" + trimmed + ")");

    if (multiplying) {
        return wrapped + "*" + scaleStr;
    }
    return wrapped + "/" + scaleStr;
}

} // namespace expr
