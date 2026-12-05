#ifndef USERMATHEXPR_H
#define USERMATHEXPR_H

#include "common/NumberFormat.h"

#include <optional>
#include <string>
#include <string_view>

namespace expr {

struct UserMathOptions {
    // When set, allows SI unit suffixes matching this family (e.g. "2 * 512 kW", "1.5 GW / 3", "500k")
    // and converts them into `si_unit->prefixIndex` display units.
    std::optional<numfmt::SiUnitSpec> si_unit;

    // If false, evaluated values < 0 fail validation.
    bool allow_negative = true;

    // Optional inclusive bounds. When clamp_to_bounds is false, out-of-range values fail validation.
    std::optional<double> min_value;
    std::optional<double> max_value;
    bool clamp_to_bounds = false;

    // If true, requires an integer result (within 1e-9 tolerance) and rounds to the exact integer.
    bool integer_mode = false;
};

struct UserMathEvalResult {
    bool ok = false;
    double value = 0.0;
    std::string error;
    // True when the input is a non-trivial formula (contains operators, parens, functions, or SI suffixes),
    // false for a plain decimal number literal like "120" or "-3.5".
    bool is_formula = false;
};

// Trims leading and trailing ASCII whitespace.
std::string trimMathExpr(std::string_view input);

// Returns true when `input` (after trimming) is a non-empty formula expression rather than a
// plain decimal literal (e.g. "144*16", "100/3", "500 kW", "min(10, 20)" -> true; "120", "0.5" -> false).
bool isMathFormula(std::string_view input);

// Formats a finite number into shortest exact round-trip decimal text suitable as a formula literal.
std::string formatNumberAsFormula(double value, bool integerMode = false);

// Evaluates a pure scalar user math expression (+, -, *, /, %, ^, unary -, parens, math built-ins,
// and optional SI suffixes) without entity references.
UserMathEvalResult evalUserMathExpr(std::string_view input, const UserMathOptions& options = {});

// Rewrites an expression authored under display multiplier `fromMultiplier` into an equivalent
// expression under `toMultiplier` (e.g. "144*16" from /min (60) to /s (1) -> "(144*16)/60";
// plain "1" from /s (1) to /min (60) -> "60").
std::string rewriteScaledExpr(std::string_view input, double fromMultiplier, double toMultiplier);

} // namespace expr

#endif // USERMATHEXPR_H
