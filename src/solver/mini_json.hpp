// mini_json.hpp — Tiny extraction helpers over JSON text. NOT a full parser:
// the HEXUDON server emits predictable, well-formed JSON and we only need
// scalar/array-of-int extraction. Robust to whitespace, fails safe (-1/empty).
#pragma once
#include <string>
#include <vector>
#include <cstdlib>

namespace hexudon {

namespace mj {

inline size_t skipWs(const std::string& s, size_t i) {
    while (i < s.size() && (s[i]==' '||s[i]=='\t'||s[i]=='\n'||s[i]=='\r')) ++i;
    return i;
}

inline bool findKey(const std::string& s, const std::string& key, size_t& out) {
    std::string pat = "\"" + key + "\"";
    size_t p = 0;
    while ((p = s.find(pat, p)) != std::string::npos) {
        size_t q = skipWs(s, p + pat.size());
        if (q < s.size() && s[q] == ':') { out = skipWs(s, q + 1); return true; }
        ++p;
    }
    return false;
}

inline long long num(const std::string& s, const std::string& key, long long dflt = -1) {
    size_t p;
    if (!findKey(s, key, p)) return dflt;
    return strtoll(s.c_str() + p, nullptr, 10);
}

inline double fnum(const std::string& s, const std::string& key, double dflt = -1) {
    size_t p;
    if (!findKey(s, key, p)) return dflt;
    return strtod(s.c_str() + p, nullptr);
}

inline std::string str(const std::string& s, const std::string& key) {
    size_t p;
    if (!findKey(s, key, p)) return {};
    if (p >= s.size() || s[p] != '"') return {};
    size_t q = s.find('"', p + 1);
    return q == std::string::npos ? std::string() : s.substr(p + 1, q - p - 1);
}

// Array of integers at `key` (flat, no nesting inside): [1,2,3]
inline std::vector<long long> intArray(const std::string& s, const std::string& key) {
    std::vector<long long> out;
    size_t p;
    if (!findKey(s, key, p) || p >= s.size() || s[p] != '[') return out;
    size_t q = s.find(']', p);
    if (q == std::string::npos) return out;
    const char* c = s.c_str() + p + 1;
    const char* end = s.c_str() + q;
    while (c < end) {
        while (c < end && (*c==' '||*c==','||*c=='\n')) ++c;
        if (c >= end) break;
        char* e2 = nullptr;
        long long v = strtoll(c, &e2, 10);
        if (e2 == c) break;
        out.push_back(v);
        c = e2;
        // tolerate FLOAT literals ("45.0"): strtoll stops at '.', which used
        // to abort the WHOLE array on element 2 (live boards ship daySeconds
        // as floats -> schedule truncated to 1 day, match cap short by days,
        // per-day deadlines all defaulted to sentinel). Skip the fraction.
        if (c < end && *c == '.') {
            ++c;
            while (c < end && *c >= '0' && *c <= '9') ++c;
        }
    }
    return out;
}

// Array of integers given as a raw literal "[1,2,3]" (no key lookup).
inline std::vector<long long> arrayLiteral(const std::string& lit) {
    std::vector<long long> out;
    if (lit.empty() || lit[0] != '[') return out;
    size_t q = lit.find(']');
    if (q == std::string::npos) return out;
    const char* c = lit.c_str() + 1;
    const char* end = lit.c_str() + q;
    while (c < end) {
        while (c < end && (*c==' '||*c==','||*c=='\n'||*c=='\r'||*c=='\t')) ++c;
        if (c >= end) break;
        char* e2 = nullptr;
        long long v = strtoll(c, &e2, 10);
        if (e2 == c) break;
        out.push_back(v);
        c = e2;
    }
    return out;
}

// Array of arrays of ints: [[1,2],[3]] — small state machine over brackets.
inline std::vector<std::vector<long long>> intArray2D(const std::string& s, const std::string& key) {
    std::vector<std::vector<long long>> out;
    size_t p;
    if (!findKey(s, key, p) || p >= s.size() || s[p] != '[') return out;
    // locate the balanced extent of the outer array
    size_t depth = 0, end = std::string::npos;
    for (size_t i = p; i < s.size(); ++i) {
        if (s[i] == '[') ++depth;
        else if (s[i] == ']') { --depth; if (depth == 0) { end = i; break; } }
    }
    if (end == std::string::npos) return out;
    // scan inner arrays
    size_t i = p + 1;
    while (i < end) {
        while (i < end && s[i] != '[') ++i;         // find next inner array
        if (i >= end) break;
        size_t j = i + 1, d = 1;
        while (j < end && d > 0) {
            if (s[j] == '[') ++d; else if (s[j] == ']') --d;
            ++j;
        }
        out.push_back(arrayLiteral(s.substr(i, j - i)));
        i = j;
    }
    return out;
}

// Balanced-extent of the array at `key`: returns "[...]" inclusive substring.
inline std::string arrayAt(const std::string& s, const std::string& key) {
    size_t p;
    if (!findKey(s, key, p) || p >= s.size() || s[p] != '[') return {};
    size_t depth = 0;
    for (size_t i = p; i < s.size(); ++i) {
        if (s[i] == '[') ++depth;
        else if (s[i] == ']') { --depth; if (depth == 0) return s.substr(p, i - p + 1); }
    }
    return {};
}

// Objects inside an array: "{...},{...}" — extracted substrings.
inline std::vector<std::string> objectsInArray(const std::string& s, const std::string& key) {
    std::vector<std::string> out;
    std::string arr = arrayAt(s, key);
    size_t i = 0;
    while (true) {
        size_t o = arr.find('{', i);
        if (o == std::string::npos) break;
        size_t d = 1, j = o + 1;
        while (j < arr.size() && d > 0) {
            if (arr[j] == '{') ++d; else if (arr[j] == '}') --d;
            ++j;
        }
        if (d != 0) break;
        out.push_back(arr.substr(o, j - o));
        i = j;
    }
    return out;
}

} // namespace mj

} // namespace hexudon
