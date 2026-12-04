// glsl_scalarize.cpp - see glsl_scalarize.h.
#include "platform/gfx/glsl_scalarize.h"

#include <atomic>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "platform/log.h"

namespace dotd::gfx::cg {

namespace {

bool IsIdent(char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_'; }

// `text` with every whole-word `name` replaced by `with`.
std::string ReplaceWord(const std::string& text, const std::string& name, const std::string& with) {
    std::string out;
    size_t i = 0;
    while (i < text.size()) {
        const size_t at = text.find(name, i);
        if (at == std::string::npos) break;
        const size_t end = at + name.size();
        const bool word = (at == 0 || !IsIdent(text[at - 1])) && (end >= text.size() || !IsIdent(text[end]));
        out.append(text, i, at - i);
        out += word ? with : name;
        i = end;
    }
    out.append(text, i, std::string::npos);
    return out;
}

// The two loop headers the translator writes for a constant count over `i` (with and without the init's parentheses).
// Returns the count and the position after the header's ')' (npos when `at` is not such a header).
bool ParseLoopHeader(const std::string& s, size_t at, int* count, size_t* after) {
    static const char* const kHeads[] = {"for ((i = 0); (i < ", "for (i = 0; (i < "};
    for (const char* head : kHeads) {
        const size_t n = std::strlen(head);
        if (s.compare(at, n, head) != 0) continue;
        size_t p = at + n;
        int value = 0, digits = 0;
        while (p < s.size() && std::isdigit(static_cast<unsigned char>(s[p])) != 0 && digits < 3) value = value * 10 + (s[p++] - '0'), ++digits;
        static const char kTail[] = "); (i++))";
        if (digits == 0 || s.compare(p, sizeof(kTail) - 1, kTail) != 0) return false;
        *count = value;
        *after = p + sizeof(kTail) - 1;
        return true;
    }
    return false;
}

// Step 1: the loops over i with a literal count up to 16, unrolled.
std::string UnrollLoops(std::string s) {
    size_t from = 0;
    for (;;) {
        const size_t at = s.find("for (", from);
        if (at == std::string::npos) break;
        int count = 0;
        size_t after = 0;
        if (at > 0 && IsIdent(s[at - 1])) {
            from = at + 5;
            continue;
        }
        if (!ParseLoopHeader(s, at, &count, &after) || count > 16) {
            from = at + 5;
            continue;
        }
        size_t open = after;
        while (open < s.size() && (s[open] == ' ' || s[open] == '\n' || s[open] == '\r')) ++open;
        if (open >= s.size() || s[open] != '{') {
            from = at + 5;
            continue;
        }
        int depth = 0;
        size_t close = open;
        for (; close < s.size(); ++close) {
            if (s[close] == '{') ++depth;
            if (s[close] == '}' && --depth == 0) break;
        }
        if (close >= s.size()) break;
        const std::string body = s.substr(open + 1, close - open - 1);
        std::string unrolled = "{\n";
        for (int k = 0; k < count; ++k) unrolled += "{" + ReplaceWord(body, "i", std::to_string(k)) + "}\n";
        unrolled += "i = " + std::to_string(count) + ";\n}";
        s.replace(at, close + 1 - at, unrolled);
        from = at;  // (an inner loop of the body is unrolled next)
    }
    return s;
}

// Step 2: "[(a + b)]" with two literals as "[a+b]".
std::string FoldIndices(const std::string& s) {
    std::string out;
    size_t i = 0;
    while (i < s.size()) {
        const size_t at = s.find("[(", i);
        if (at == std::string::npos) break;
        size_t p = at + 2;
        auto number = [&](int* v) {
            int digits = 0;
            *v = 0;
            while (p < s.size() && std::isdigit(static_cast<unsigned char>(s[p])) != 0) *v = *v * 10 + (s[p++] - '0'), ++digits;
            return digits > 0;
        };
        int a = 0, b = 0;
        out.append(s, i, at - i);
        if (number(&a) && s.compare(p, 3, " + ") == 0 && (p += 3, number(&b)) && s.compare(p, 2, ")]") == 0) {
            out += "[" + std::to_string(a + b) + "]";
            i = p + 2;
        } else {
            out += "[(";
            i = at + 2;
        }
    }
    out.append(s, i, std::string::npos);
    return out;
}

struct Lines {
    std::vector<std::string> lines;
    explicit Lines(const std::string& s) {
        size_t i = 0;
        while (i <= s.size()) {
            const size_t nl = s.find('\n', i);
            if (nl == std::string::npos) {
                if (i < s.size()) lines.push_back(s.substr(i));
                break;
            }
            lines.push_back(s.substr(i, nl - i));
            i = nl + 1;
        }
    }
    std::string Join(bool trailingNewline) const {
        std::string out;
        for (size_t k = 0; k < lines.size(); ++k) out += lines[k] + (k + 1 < lines.size() || trailingNewline ? "\n" : "");
        return out;
    }
};

// A declaration line "[in |out ]vec4 NAME[N];" (indented for a struct member): the name and N.
bool ParseArrayDeclaration(const std::string& line, std::string* name, int* count, std::string* prefix) {
    size_t p = line.find_first_not_of(' ');
    if (p == std::string::npos) return false;
    size_t q = p;
    if (line.compare(q, 3, "in ") == 0) q += 3;
    else if (line.compare(q, 4, "out ") == 0) q += 4;
    if (line.compare(q, 5, "vec4 ") != 0) return false;
    q += 5;
    const size_t n0 = q;
    while (q < line.size() && IsIdent(line[q])) ++q;
    if (q == n0 || q >= line.size() || line[q] != '[') return false;
    const size_t n1 = q++;
    int value = 0, digits = 0;
    while (q < line.size() && std::isdigit(static_cast<unsigned char>(line[q])) != 0) value = value * 10 + (line[q++] - '0'), ++digits;
    if (digits == 0 || line.compare(q, 2, "];") != 0 || q + 2 != line.size()) return false;
    *name = line.substr(n0, n1 - n0);
    *count = value;
    *prefix = line.substr(0, n0);  // indentation and qualifier and "vec4 "
    return value >= 1 && value <= 16;
}

// "LHS = RHS;" (after indentation) where both sides are a candidate array, unindexed, optionally behind "x.": the two
// sides' text and names.
bool ParseWholeCopy(const std::string& line, const std::map<std::string, int>& arrays, std::string* lhs, std::string* rhs,
                    std::string* lhsName, std::string* rhsName) {
    const size_t p = line.find_first_not_of(' ');
    if (p == std::string::npos) return false;
    const size_t eq = line.find(" = ", p);
    if (eq == std::string::npos || line.size() < 1 || line.back() != ';') return false;
    *lhs = line.substr(p, eq - p);
    *rhs = line.substr(eq + 3, line.size() - 1 - (eq + 3));
    auto nameOf = [&](const std::string& side, std::string* name) {
        for (char c : side) {
            if (!IsIdent(c) && c != '.') return false;
        }
        const size_t dot = side.rfind('.');
        *name = dot == std::string::npos ? side : side.substr(dot + 1);
        return arrays.count(*name) != 0;
    };
    return nameOf(*lhs, lhsName) && nameOf(*rhs, rhsName) && arrays.at(*lhsName) == arrays.at(*rhsName);
}

// Whether every use of `name` in `line` is a literal index.
bool UsesAreLiteral(const std::string& line, const std::string& name) {
    size_t i = 0;
    while ((i = line.find(name, i)) != std::string::npos) {
        const size_t end = i + name.size();
        const bool word = (i == 0 || !IsIdent(line[i - 1])) && (end >= line.size() || !IsIdent(line[end]));
        i = end;
        if (!word) continue;
        if (end >= line.size() || line[end] != '[') return false;
        size_t p = end + 1;
        const size_t d0 = p;
        while (p < line.size() && std::isdigit(static_cast<unsigned char>(line[p])) != 0) ++p;
        if (p == d0 || p >= line.size() || line[p] != ']') return false;
    }
    return true;
}

// `line` with every "name[k]" as "name_k".
std::string RenameIndexed(const std::string& line, const std::string& name) {
    std::string out;
    size_t i = 0, at;
    while ((at = line.find(name, i)) != std::string::npos) {
        const size_t end = at + name.size();
        const bool word = (at == 0 || !IsIdent(line[at - 1])) && end < line.size() && line[end] == '[';
        out.append(line, i, end - i);
        i = end;
        if (!word) continue;
        size_t p = end + 1;
        while (p < line.size() && std::isdigit(static_cast<unsigned char>(line[p])) != 0) ++p;
        if (p < line.size() && line[p] == ']' && p > end + 1) {
            out += "_" + line.substr(end + 1, p - end - 1);
            i = p + 1;
        }
    }
    out.append(line, i, std::string::npos);
    return out;
}

bool ContainsWord(const std::string& line, const std::string& name) { return ReplaceWord(line, name, "") != line; }

}  // namespace

bool ScalarizeEnabled() {
    static const bool on = [] {
#if defined(__EMSCRIPTEN__) || defined(__ANDROID__)
        bool enabled = true;  // (web + Android: phone GPUs, especially Adreno)
#else
        bool enabled = false;
#endif
        if (const char* env = std::getenv("DOTD_SCALARIZE")) enabled = std::strcmp(env, "0") != 0;
        DOTD_LOG("cg: light arrays %s", enabled ? "as plain variables" : "as arrays");
        return enabled;
    }();
    return on;
}

bool Scalarize(std::string* vertexGlsl, std::string* pixelGlsl) {
    std::string* stages[2] = {vertexGlsl, pixelGlsl};
    for (std::string* s : stages) *s = FoldIndices(UnrollLoops(*s));
    Lines lines[2] = {Lines(*vertexGlsl), Lines(*pixelGlsl)};
    // The candidates: every non-uniform vec4 array of either stage (the same name in both has the same count: the
    // varyings; struct members of the two stages share their names too and are handled alike).
    std::map<std::string, int> arrays;
    std::string name, prefix;
    int count = 0;
    for (const Lines& l : lines) {
        for (const std::string& line : l.lines) {
            if (!ParseArrayDeclaration(line, &name, &count, &prefix)) continue;
            const auto found = arrays.find(name);
            if (found != arrays.end() && found->second != count) return false;
            arrays[name] = count;
        }
    }
    if (arrays.empty()) return true;
    // Every use a literal index, a whole-array copy or the declaration; else nothing is renamed.
    std::string lhs, rhs, lhsName, rhsName;
    for (const Lines& l : lines) {
        for (const std::string& line : l.lines) {
            if (ParseArrayDeclaration(line, &name, &count, &prefix)) continue;
            if (ParseWholeCopy(line, arrays, &lhs, &rhs, &lhsName, &rhsName)) continue;
            for (const auto& [array, n] : arrays) {
                if (!UsesAreLiteral(line, array)) {
                    static std::atomic<bool> logged{false};  // (the prebuild's translation threads)
                    if (!logged.exchange(true)) DOTD_LOG("cg: light arrays left as arrays in a variant (a use of %s: %s)", array.c_str(), line.c_str());
                    return false;
                }
            }
        }
    }
    for (int stage = 0; stage < 2; ++stage) {
        std::vector<std::string> out;
        for (const std::string& line : lines[stage].lines) {
            if (ParseArrayDeclaration(line, &name, &count, &prefix)) {
                for (int k = 0; k < count; ++k) out.push_back(prefix + name + "_" + std::to_string(k) + ";");
                continue;
            }
            if (ParseWholeCopy(line, arrays, &lhs, &rhs, &lhsName, &rhsName)) {
                const std::string indent = line.substr(0, line.find_first_not_of(' '));
                for (int k = 0; k < arrays[lhsName]; ++k) out.push_back(indent + lhs + "_" + std::to_string(k) + " = " + rhs + "_" + std::to_string(k) + ";");
                continue;
            }
            std::string renamed = line;
            for (const auto& [array, n] : arrays) {
                if (ContainsWord(renamed, array)) renamed = RenameIndexed(renamed, array);
            }
            out.push_back(renamed);
        }
        std::string& text = *stages[stage];
        const bool trailing = !text.empty() && text.back() == '\n';
        lines[stage].lines = std::move(out);
        text = lines[stage].Join(trailing);
    }
    return true;
}

}  // namespace dotd::gfx::cg
