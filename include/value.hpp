// =============================================================================
// value.hpp — numeric-aware value parsing and comparison
// =============================================================================
//
// WHAT:  Every cell loaded from a CSV file is stored as plain text (a
//        std::string). This file provides the small set of helpers needed to
//        treat that text as a *number* when it looks like one, and fall back
//        to plain text comparison otherwise.
//
// WHY:   SQL is loosely typed when it comes to comparing values: `age > 30`
//        should compare numerically (so "9" < "10"), but `name = 'Bob'`
//        must compare as text. Rather than inventing a tagged "Value" union
//        type that every part of the engine has to carry around, we keep
//        storage dead simple (strings) and make the *comparison* layer smart
//        about numbers. This keeps Table/CSV loading trivial and puts all the
//        "is this numeric?" logic in exactly one place.
// =============================================================================

#pragma once

#include <string>
#include <cstdlib>
#include <cctype>

namespace minisql {

// Trims leading/trailing whitespace. CSV fields and query literals can pick
// up stray spaces (e.g. "SELECT a, b" or a field written as " 42") and we
// don't want that to break numeric detection or string equality.
inline std::string trim(const std::string& s) {
    size_t start = 0;
    size_t end = s.size();
    while (start < end && std::isspace(static_cast<unsigned char>(s[start]))) start++;
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) end--;
    return s.substr(start, end - start);
}

// Tries to parse `text` as a floating point number. Returns true only if the
// ENTIRE (trimmed) string was consumed by the parse — "42abc" is not a
// number, it's a string that happens to start with digits.
//
// This hand-rolled scanner handles the common case (an optional sign,
// digits, an optional '.', more digits — i.e. everything a CSV of prices,
// ids, or quantities actually contains) without calling the C library's
// strtod(). That's not a micro-optimization for its own sake: this function
// runs once per cell on every WHERE/ORDER BY comparison, so for a 100k-row
// table it's called ~100k+ times per query, and on this project's build
// toolchain strtod() turned out to cost ~400ns/call (likely locale-handling
// overhead inside the CRT) versus ~10ns/call for scanning digits directly
// — a ~40x difference that was the difference between meeting and missing
// the 50ms performance target (see README's performance section). Anything
// this simple scanner can't handle (scientific notation like "1.5e10", or
// genuinely malformed input) falls back to strtod() below; that path is
// rare enough in realistic CSV data that its cost doesn't matter.
inline bool tryParseNumber(const std::string& raw, double& outValue) {
    size_t start = 0, end = raw.size();
    while (start < end && std::isspace(static_cast<unsigned char>(raw[start]))) start++;
    while (end > start && std::isspace(static_cast<unsigned char>(raw[end - 1]))) end--;
    if (start >= end) return false;

    size_t i = start;
    bool negative = (raw[i] == '-');
    if (raw[i] == '+' || raw[i] == '-') i++;

    bool sawDigits = false;
    double intPart = 0.0;
    while (i < end && raw[i] >= '0' && raw[i] <= '9') {
        intPart = intPart * 10.0 + (raw[i] - '0');
        i++;
        sawDigits = true;
    }

    double fracPart = 0.0, fracScale = 1.0;
    if (i < end && raw[i] == '.') {
        i++;
        while (i < end && raw[i] >= '0' && raw[i] <= '9') {
            fracPart = fracPart * 10.0 + (raw[i] - '0');
            fracScale *= 10.0;
            i++;
            sawDigits = true;
        }
    }

    if (sawDigits && i == end) {
        double magnitude = intPart + fracPart / fracScale;
        outValue = negative ? -magnitude : magnitude;
        return true;
    }

    // Fallback for exponents / anything the fast path didn't fully consume.
    std::string text = raw.substr(start, end - start);
    const char* begin = text.c_str();
    char* strtodEnd = nullptr;
    double parsed = std::strtod(begin, &strtodEnd);
    if (strtodEnd == begin || *strtodEnd != '\0') return false; // not purely numeric
    outValue = parsed;
    return true;
}

inline bool isNumeric(const std::string& text) {
    double unused;
    return tryParseNumber(text, unused);
}

// The three-way comparison every operator (=, !=, <, >, <=, >=) is built on.
// Returns <0 if a<b, 0 if a==b, >0 if a>b.
//
// Numeric-aware rule: if BOTH sides parse as numbers, compare them as
// doubles (so "9" < "10"). Otherwise compare the raw text lexicographically
// (so "apple" < "banana", and "9" < "abc" simply by character code — SQL
// databases do the same thing when types don't match numerically).
inline int compareValues(const std::string& a, const std::string& b) {
    double numA, numB;
    bool aIsNum = tryParseNumber(a, numA);
    bool bIsNum = tryParseNumber(b, numB);

    if (aIsNum && bIsNum) {
        if (numA < numB) return -1;
        if (numA > numB) return 1;
        return 0;
    }
    return a.compare(b) < 0 ? -1 : (a == b ? 0 : 1);
}

} // namespace minisql
