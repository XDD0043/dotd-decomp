// glsl_mobile.cpp - see glsl_mobile.h.
#include "platform/gfx/glsl_mobile.h"

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "platform/log.h"

namespace dotd::gfx::cg {

namespace {

bool Switch(const char* name, const char* what, bool defaultOn = false) {
    const char* env = std::getenv(name);
    const bool on = env != nullptr ? (std::strcmp(env, "1") == 0) : defaultOn;
    if (on) DOTD_LOG("cg: %s (%s=1)", what, name);
    return on;
}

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

// The tail cg_to_glsl.cpp appends to the pixel main (its first and last lines).
constexpr const char kTailStart[] = "  if (dotd_alphaCoverage != 0) {\n";
constexpr const char kTailEnd[] = "    if (!keep) discard;\n  }\n";

constexpr const char kSkinLoop[] = "for ((wi = 0); (wi < numWeights); (wi++))";
constexpr const char kSkinCount[] = "int numWeights = 0;\n";

}  // namespace

#ifdef __ANDROID__
constexpr bool kMobileDefaultOn = true;
#else
constexpr bool kMobileDefaultOn = false;
#endif

bool DiscardSplitEnabled() {
    static const bool on = Switch("DOTD_DISCARD_SPLIT", "a second program without the alpha-test tail for the draws without an alpha test", kMobileDefaultOn);
    return on;
}

std::string WithoutAlphaTestTail(const std::string& pixelGlsl) {
    const size_t start = pixelGlsl.find(kTailStart);
    if (start == std::string::npos) return std::string();
    const size_t end = pixelGlsl.find(kTailEnd, start);
    if (end == std::string::npos) return std::string();
    const size_t after = end + sizeof(kTailEnd) - 1;
    // The tail is the last thing in main: "}" follows (and nothing else uses "discard").
    if (pixelGlsl.compare(after, 1, "}") != 0) return std::string();
    std::string out = pixelGlsl.substr(0, start) + pixelGlsl.substr(after);
    if (out.find("discard") != std::string::npos) return std::string();
    return out;
}

bool UnrollSkinEnabled() {
    static const bool on = Switch("DOTD_UNROLL_SKIN", "the skinning loop unrolled", kMobileDefaultOn);
    return on;
}

std::string UnrollSkinLoop(const std::string& vertexGlsl) {
    std::string s = vertexGlsl;
    size_t from = 0;
    for (;;) {
        const size_t at = s.find(kSkinLoop, from);
        if (at == std::string::npos) break;
        from = at + 1;
        // The count: the declaration before the loop, then only "(numWeights = N);" lines and the lines that do not
        // name numWeights; the last literal wins.
        const size_t decl = s.rfind(kSkinCount, at);
        if (decl == std::string::npos) continue;
        int count = -1;
        bool plain = true;
        size_t line = decl + sizeof(kSkinCount) - 1;
        while (line < at && plain) {
            const size_t nl = s.find('\n', line);
            if (nl == std::string::npos || nl > at) break;
            const std::string text = s.substr(line, nl - line);
            line = nl + 1;
            if (ReplaceWord(text, "numWeights", "") == text) continue;  // does not name it
            int value = 0;
            char tail = 0;
            if (std::sscanf(text.c_str(), "(numWeights = %d)%c", &value, &tail) == 2 && tail == ';' &&
                text == "(numWeights = " + std::to_string(value) + ");") {
                count = value;
            } else {
                plain = false;
            }
        }
        if (!plain || count < 1 || count > 4) continue;
        size_t open = at + sizeof(kSkinLoop) - 1;
        while (open < s.size() && (s[open] == ' ' || s[open] == '\n' || s[open] == '\r')) ++open;
        if (open >= s.size() || s[open] != '{') continue;
        int depth = 0;
        size_t close = open;
        for (; close < s.size(); ++close) {
            if (s[close] == '{') ++depth;
            if (s[close] == '}' && --depth == 0) break;
        }
        if (close >= s.size()) break;
        const std::string body = s.substr(open + 1, close - open - 1);
        if (ReplaceWord(body, "numWeights", "") != body) continue;  // (the count must not change inside)
        std::string unrolled = "{\n";
        for (int k = 0; k < count; ++k) unrolled += "{" + ReplaceWord(body, "wi", std::to_string(k)) + "}\n";
        unrolled += "wi = " + std::to_string(count) + ";\n}";
        s.replace(at, close + 1 - at, unrolled);
    }
    return s;
}

bool TrimVaryingsEnabled() {
    static const bool on = Switch("DOTD_TRIM_VARYINGS", "the texture coordinate varying as a vec2", kMobileDefaultOn);
    return on;
}

namespace {
// `s` with the one line `from` (a whole line) as `to`; false when it is not there exactly once.
bool ReplaceLine(std::string* s, const std::string& from, const std::string& to) {
    size_t found = std::string::npos, at = 0;
    int count = 0;
    while ((at = s->find(from, at)) != std::string::npos) {
        const bool starts = at == 0 || (*s)[at - 1] == '\n';
        const size_t end = at + from.size();
        const bool ends = end == s->size() || (*s)[end] == '\n' || (*s)[end] == '\r';
        if (starts && ends) {
            found = at;
            ++count;
        }
        at = end;
    }
    if (count != 1) return false;
    s->replace(found, from.size(), to);
    return true;
}

// Every line of `s` that contains `name`, one by one.
template <typename F>
bool EveryLineWith(const std::string& s, const char* name, F ok) {
    size_t at = 0;
    while ((at = s.find(name, at)) != std::string::npos) {
        const size_t begin = s.rfind('\n', at) == std::string::npos ? 0 : s.rfind('\n', at) + 1;
        size_t end = s.find('\n', at);
        if (end == std::string::npos) end = s.size();
        std::string line = s.substr(begin, end - begin);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!ok(line, begin)) return false;
        at = end;
    }
    return true;
}
}  // namespace

bool TrimVaryings(std::string* vertexGlsl, std::string* pixelGlsl) {
    static const char kName[] = "m_f4basetex";
    static const char kZero[] = "(Vout.m_f4basetex.zw = vec2(0.0, 0.0));";
    const std::string& vs = *vertexGlsl;
    if (vs.find("out vec4 v_m_f4basetex;") == std::string::npos) return false;
    // The vertex stage: the member, the output and its copy, the .xy write (from something else) and the .zw zero
    // write, unconditional (at the entry function's top level, depth 1).
    const size_t entry = vs.find("SVertexOutput VertexShaderMain(");
    if (entry == std::string::npos) return false;
    // Vout only ever by member (no whole-struct copy or argument that could write .zw).
    const bool byMember = EveryLineWith(vs, "Vout", [&](const std::string& line, size_t) {
        if (line == "SVertexOutput Vout;" || line == "return Vout;") return true;
        for (size_t at = line.find("Vout"); at != std::string::npos; at = line.find("Vout", at + 4)) {
            if (at > 0 && IsIdent(line[at - 1])) continue;
            if (at + 4 >= line.size() || line[at + 4] != '.') return false;
        }
        return true;
    });
    if (!byMember) return false;
    // Every other use of the member: its .xy (written or read).
    auto onlyXy = [&](const std::string& line) {
        for (size_t at = line.find(kName); at != std::string::npos; at = line.find(kName, at + 1)) {
            const size_t end = at + sizeof(kName) - 1;
            if (at < 5 || line.compare(at - 5, 5, "Vout.") != 0 || line.compare(end, 3, ".xy") != 0) return false;
            if (end + 3 < line.size() && IsIdent(line[end + 3])) return false;
        }
        return true;
    };
    int zeros = 0;
    const bool vsOk = EveryLineWith(vs, kName, [&](const std::string& line, size_t begin) {
        if (line == "  vec4 m_f4basetex;" || line == "out vec4 v_m_f4basetex;" || line == "  v_m_f4basetex = cg_out.m_f4basetex;") return true;
        if (onlyXy(line)) return true;
        if (line != kZero || begin < entry) return false;
        int depth = 0;
        for (size_t i = entry; i < begin; ++i) depth += vs[i] == '{' ? 1 : vs[i] == '}' ? -1 : 0;
        ++zeros;
        return depth == 1;
    });
    if (!vsOk || zeros != 1) return false;
    // The pixel stage: only the member, the input and its copy name the varying (the member's every use then reads
    // what it read before).
    const bool psOk = EveryLineWith(*pixelGlsl, "v_m_f4basetex", [&](const std::string& line, size_t) {
        return line == "in vec4 v_m_f4basetex;" || line == "  cg_in0.m_f4basetex = v_m_f4basetex;";
    });
    if (!psOk) return false;
    std::string v = vs, p = *pixelGlsl;
    if (!ReplaceLine(&v, "out vec4 v_m_f4basetex;", "out vec2 v_m_f4basetex;") ||
        !ReplaceLine(&v, "  v_m_f4basetex = cg_out.m_f4basetex;", "  v_m_f4basetex = cg_out.m_f4basetex.xy;") ||
        !ReplaceLine(&p, "in vec4 v_m_f4basetex;", "in vec2 v_m_f4basetex;") ||
        !ReplaceLine(&p, "  cg_in0.m_f4basetex = v_m_f4basetex;", "  cg_in0.m_f4basetex = vec4(v_m_f4basetex, 0.0, 0.0);")) {
        return false;
    }
    *vertexGlsl = std::move(v);
    *pixelGlsl = std::move(p);
    return true;
}

}  // namespace dotd::gfx::cg
