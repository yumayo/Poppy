#include "text.h"
#include <algorithm>
#include <cctype>
#include <limits>

namespace poppy {
void appendUtf8(std::string& s, char32_t c) {
    if (c > 0x10ffff || (c >= 0xd800 && c <= 0xdfff)) c = 0xfffd;
    if (c < 0x80) s += static_cast<char>(c);
    else if (c < 0x800) { s += static_cast<char>(0xc0 | (c >> 6)); s += static_cast<char>(0x80 | (c & 63)); }
    else if (c < 0x10000) { s += static_cast<char>(0xe0 | (c >> 12)); s += static_cast<char>(0x80 | ((c >> 6) & 63)); s += static_cast<char>(0x80 | (c & 63)); }
    else { s += static_cast<char>(0xf0 | (c >> 18)); s += static_cast<char>(0x80 | ((c >> 12) & 63)); s += static_cast<char>(0x80 | ((c >> 6) & 63)); s += static_cast<char>(0x80 | (c & 63)); }
}
char32_t decodeUtf8(std::string_view s, size_t& p, bool final) {
    if (p >= s.size()) return 0;
    const auto first = static_cast<unsigned char>(s[p]);
    if (first < 0x80) { ++p; return first; }
    const int n = first >= 0xc2 && first <= 0xdf ? 2 : first >= 0xe0 && first <= 0xef ? 3 : first >= 0xf0 && first <= 0xf4 ? 4 : 0;
    if (!n) { ++p; return 0xfffd; }
    const size_t available = std::min(static_cast<size_t>(n), s.size() - p);
    for (size_t i = 1; i < available; ++i) {
        if ((static_cast<unsigned char>(s[p + i]) & 0xc0) != 0x80) { ++p; return 0xfffd; }
    }
    if (available < static_cast<size_t>(n)) { if (final) ++p; return 0xfffd; }
    char32_t c = first & (0x7f >> n);
    for (int i = 1; i < n; ++i) c = (c << 6) | (static_cast<unsigned char>(s[p + i]) & 63);
    if ((n == 2 && c < 0x80) || (n == 3 && c < 0x800) || (n == 4 && c < 0x10000) || c > 0x10ffff || (c >= 0xd800 && c <= 0xdfff)) { ++p; return 0xfffd; }
    p += n;
    return c;
}
int cellWidth(char32_t c) {
    if ((c >= 0x300 && c <= 0x36f) || (c >= 0xfe00 && c <= 0xfe0f)) return 0;
    return c >= 0x1100 && (c <= 0x115f || c == 0x2329 || c == 0x232a ||
        (c >= 0x2e80 && c <= 0xa4cf && c != 0x303f) || (c >= 0xac00 && c <= 0xd7a3) ||
        (c >= 0xf900 && c <= 0xfaff) || (c >= 0xfe10 && c <= 0xfe6f) ||
        (c >= 0xff00 && c <= 0xff60) || (c >= 0xffe0 && c <= 0xffe6) ||
        (c >= 0x1f300 && c <= 0x1faff) || (c >= 0x20000 && c <= 0x3fffd)) ? 2 : 1;
}
bool decodeText(std::string bytes, std::string& out, std::string& encoding, std::string& error) {
    if (bytes.size() >= 2 && ((static_cast<uint8_t>(bytes[0]) == 0xff && static_cast<uint8_t>(bytes[1]) == 0xfe) ||
        (static_cast<uint8_t>(bytes[0]) == 0xfe && static_cast<uint8_t>(bytes[1]) == 0xff))) {
        const bool le = static_cast<uint8_t>(bytes[0]) == 0xff;
        encoding = le ? "UTF-16 LE" : "UTF-16 BE";
        if (bytes.size() % 2) { error = "Invalid UTF-16 file."; return false; }
        auto unit = [&](size_t p) -> uint16_t { const auto a = static_cast<uint8_t>(bytes[p]), b = static_cast<uint8_t>(bytes[p + 1]); return le ? a | (b << 8) : (a << 8) | b; };
        out.clear(); out.reserve(bytes.size());
        for (size_t p = 2; p < bytes.size(); p += 2) {
            char32_t c = unit(p);
            if (c >= 0xd800 && c <= 0xdbff) {
                if (p + 3 >= bytes.size() || unit(p + 2) < 0xdc00 || unit(p + 2) > 0xdfff) { error = "Invalid UTF-16 surrogate."; return false; }
                c = 0x10000 + ((c - 0xd800) << 10) + (unit(p + 2) - 0xdc00); p += 2;
            } else if (c >= 0xdc00 && c <= 0xdfff) { error = "Invalid UTF-16 surrogate."; return false; }
            if (!c) { error = "Binary files are not displayed."; return false; }
            appendUtf8(out, c);
            if (out.size() > maxFileBytes) { error = "Decoded text exceeds the 16 MiB preview limit."; return false; }
        }
        return true;
    }
    if (bytes.compare(0, 3, "\xef\xbb\xbf") == 0) bytes.erase(0, 3);
    size_t decodedSize = bytes.size(), copied = 0;
    if (decodedSize > maxFileBytes) { error = "Decoded text exceeds the 16 MiB preview limit."; return false; }
    std::string replaced;
    for (size_t p = 0; p < bytes.size();) {
        const size_t start = p;
        const char32_t c = decodeUtf8(bytes, p);
        if (!c) { error = "Binary files are not displayed."; return false; }
        if (c == 0xfffd && p - start == 1) {
            if (decodedSize > maxFileBytes - 2) { error = "Decoded text exceeds the 16 MiB preview limit."; return false; }
            decodedSize += 2;
            // Copy valid spans unchanged; allocate only when replacement is needed.
            if (!copied) replaced.reserve(decodedSize);
            replaced.append(bytes, copied, start - copied);
            appendUtf8(replaced, c);
            copied = p;
        }
    }
    if (copied) {
        replaced.append(bytes, copied, bytes.size() - copied);
        out = std::move(replaced);
    } else {
        out = std::move(bytes);
    }
    encoding = "UTF-8"; return true;
}
Language languageFor(std::string ext) {
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (ext == ".py" || ext == ".pyw") return Language::Python;
    if (ext == ".sh" || ext == ".bash" || ext == ".ps1" || ext == ".psm1") return Language::Shell;
    if (ext == ".json" || ext == ".jsonc") return Language::Json;
    if (ext == ".yaml" || ext == ".yml" || ext == ".toml" || ext == ".ini" || ext == ".cmake") return Language::Config;
    if (ext == ".php" || ext == ".phtml") return Language::Php;
    const std::string list = "|.c|.cc|.cpp|.cxx|.h|.hpp|.cs|.js|.jsx|.ts|.tsx|.mjs|.rs|.go|.java|.kt|.swift|.css|.scss|";
    return list.find("|" + ext + "|") != std::string::npos ? Language::CLike : Language::Plain;
}
bool registeredTextExtension(std::string ext) {
    if (ext.empty()) return false;
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (languageFor(ext) != Language::Plain) return true;
    static constexpr std::string_view list = "|.txt|.text|.md|.markdown|.rst|.log|.csv|.tsv|.html|.htm|.xhtml|.xml|.svg|.xaml|.diff|.patch|"
        ".bat|.cmd|.zsh|.fish|.lua|.rb|.pl|.sql|.r|.m|.mm|.vue|.svelte|.less|.sass|.gradle|.properties|.cfg|.conf|.env|.editorconfig|"
        ".gitignore|.gitattributes|.gitmodules|.dockerignore|.csproj|.vcxproj|.props|.targets|.sln|.manifest|.rc|.def|.in|.am|.mk|.tex|.bib|";
    return list.find("|" + ext + "|") != std::string_view::npos;
}
bool looksBinary(std::string_view bytes) {
    if (bytes.size() >= 2 && ((static_cast<uint8_t>(bytes[0]) == 0xff && static_cast<uint8_t>(bytes[1]) == 0xfe) ||
        (static_cast<uint8_t>(bytes[0]) == 0xfe && static_cast<uint8_t>(bytes[1]) == 0xff))) return false;
    if (bytes.find('\0') != std::string_view::npos) return true;
    const auto sample = bytes.substr(0, 64 * 1024);
    const bool final = sample.size() == bytes.size();
    size_t suspicious = 0, scanned = 0;
    for (size_t p = 0; p < sample.size();) {
        const size_t start = p;
        const char32_t c = decodeUtf8(sample, p, final);
        if (p == start) break;
        scanned = p;
        if ((c == 0xfffd && p - start == 1) || (c < 0x20 && c != '\t' && c != '\n' && c != '\r' && c != '\f' && c != '\v' && c != 0x1b) || c == 0x7f) ++suspicious;
    }
    return suspicious * 10 > scanned;
}
bool lossyText(std::string_view bytes, std::string& out, std::string& error) {
    out.clear(); out.reserve(std::min(bytes.size(), maxFileBytes));
    for (size_t p = 0; p < bytes.size();) {
        const size_t start = p;
        const char32_t c = decodeUtf8(bytes, p);
        if (!c || (c == 0xfffd && p - start == 1)) appendUtf8(out, 0xfffd);
        else out.append(bytes, start, p - start);
        if (out.size() > maxFileBytes) { out.clear(); error = "Decoded text exceeds the 16 MiB preview limit."; return false; }
    }
    return true;
}
std::string hexDump(std::string_view bytes, uint64_t base, uint64_t fileBytes) {
    constexpr char digits[] = "0123456789ABCDEF";
    const size_t shown = std::min(bytes.size(), maxHexDumpBytes);
    const uint64_t last = base + (shown ? shown - 1 : 0);
    int width = 8;
    while (width < 16 && (last >> (4 * width))) ++width;
    std::string out; out.reserve((shown / 16 + 2) * static_cast<size_t>(width + 70));
    for (size_t row = 0; row < shown; row += 16) {
        if (row) out += '\n';
        const uint64_t offset = base + row;
        for (int i = width - 1; i >= 0; --i) out += digits[(offset >> (4 * i)) & 15];
        out += "  ";
        const size_t count = std::min<size_t>(16, shown - row);
        for (size_t i = 0; i < 16; ++i) {
            if (i == 8) out += ' ';
            if (i < count) { const auto byte = static_cast<uint8_t>(bytes[row + i]); out += digits[byte >> 4]; out += digits[byte & 15]; out += ' '; }
            else out += "   ";
        }
        out += ' ';
        for (size_t i = 0; i < count; ++i) { const auto byte = static_cast<uint8_t>(bytes[row + i]); out += byte >= 0x20 && byte < 0x7f ? static_cast<char>(byte) : '.'; }
    }
    if (base || shown < bytes.size() || base + shown < fileBytes) {
        if (!out.empty()) out += '\n';
        out += "... Showing bytes " + std::to_string(base) + "-" + std::to_string(shown ? last : base) + " of " + std::to_string(fileBytes) + ".";
    }
    return out;
}
void lexLine(std::string_view s, Language lang, LexState& state, std::vector<Token>* tokens) {
    if (tokens) tokens->clear();
    if (lang == Language::Plain) return;
    auto emit = [&](size_t a, size_t b, Style style) { if (tokens && b > a) tokens->push_back({a, b, style}); };
    if (lang == Language::Hex) {
        // Offset, hex bytes, ASCII. The ASCII column starts 52 cells after the offset.
        if (s.empty() || !std::isxdigit(static_cast<unsigned char>(s[0]))) { emit(0, s.size(), Style::Comment); return; }
        const size_t width = std::min(s.find(' '), s.size());
        emit(0, width, Style::Number);
        if (s.size() > width + 52) emit(width + 52, s.size(), Style::String);
        return;
    }
    if (lang == Language::Diff) {
        if (!s.empty()) emit(0, s.size(), s[0] == '+' ? Style::String : s[0] == '-' ? Style::Removed : s[0] == '@' ? Style::Keyword : Style::Text);
        return;
    }
    const bool hash = lang == Language::Python || lang == Language::Shell || lang == Language::Config;
    // PHP accepts both // and # line comments; #[...] is an attribute, not a comment.
    const bool php = lang == Language::Php;
    static constexpr std::string_view keywords = "|auto|bool|break|case|catch|char|class|const|constexpr|continue|def|default|delete|do|double|elif|else|enum|except|export|extends|false|False|finally|float|fn|for|from|function|if|impl|import|in|int|interface|let|match|mod|namespace|new|null|None|override|pass|private|protected|pub|public|raise|ref|return|self|static|str|string|struct|super|switch|template|this|throw|trait|true|True|try|type|typedef|typeof|undefined|unsafe|use|using|var|virtual|void|while|with|yield|async|await|";
    // PHP keywords are case-insensitive, so words are lowercased before lookup.
    static constexpr std::string_view phpKeywords = "|abstract|and|array|as|break|callable|case|catch|class|clone|const|continue|declare|default|do|echo|else|elseif|empty|enddeclare|endfor|endforeach|endif|endswitch|endwhile|enum|extends|false|final|finally|fn|for|foreach|function|global|goto|if|implements|include|include_once|instanceof|insteadof|interface|isset|list|match|namespace|new|null|or|parent|php|print|private|protected|public|readonly|require|require_once|return|self|static|switch|this|throw|trait|true|try|unset|use|var|while|xor|yield|bool|int|float|string|void|mixed|never|object|iterable|";
    // Template literals (`...${expr}...`) can nest, so CLike tracks a stack of
    // open ${...} interpolations with their brace depths. Across lines it is
    // packed into LexState: Backtick for a plain open template, or
    // 0x80 | (interpolations - 1) << 4 | inTemplateText << 3 | innermost brace depth.
    std::vector<uint8_t> interpolations;
    bool inTemplate = false;
    if (lang == Language::CLike) {
        const auto packed = static_cast<uint8_t>(state);
        if (state == LexState::Backtick) { inTemplate = true; state = LexState::Normal; }
        else if (packed & 0x80) {
            interpolations.assign(((packed >> 4) & 7) + 1, 0);
            inTemplate = packed & 8;
            if (!inTemplate) interpolations.back() = packed & 7;
            state = LexState::Normal;
        }
    }
    size_t p = 0;
    while (p < s.size()) {
        const size_t begin = p;
        if (inTemplate) {
            size_t q = p;
            while (q < s.size() && s[q] != '`' && !(s[q] == '$' && q + 1 < s.size() && s[q + 1] == '{')) q = s[q] == '\\' ? std::min(q + 2, s.size()) : q + 1;
            if (q == s.size()) { emit(p, q, Style::String); break; }
            if (s[q] == '`') { p = q + 1; inTemplate = false; emit(begin, p, Style::String); continue; }
            emit(begin, q, Style::String); emit(q, q + 2, Style::Keyword);
            p = q + 2; inTemplate = false; interpolations.push_back(0); continue;
        }
        if (state != LexState::Normal) {
            const auto closing = state == LexState::BlockComment ? std::string_view("*/") : state == LexState::TripleSingle ? std::string_view("'''") : std::string_view("\"\"\"");
            const size_t end = s.find(closing, p);
            const Style style = state == LexState::BlockComment ? Style::Comment : Style::String;
            if (end == std::string_view::npos) { emit(p, s.size(), style); return; }
            p = end + closing.size(); state = LexState::Normal; emit(begin, p, style); continue;
        }
        if ((hash && s[p] == '#') || (!hash && s.substr(p, 2) == "//") || (php && s[p] == '#' && s.substr(p, 2) != "#[")) { emit(p, s.size(), Style::Comment); break; }
        if (!hash && s.substr(p, 2) == "/*") { state = LexState::BlockComment; emit(p, p + 2, Style::Comment); p += 2; continue; }
        if (lang == Language::Python && (s.substr(p, 3) == "'''" || s.substr(p, 3) == "\"\"\"")) {
            state = s[p] == '\'' ? LexState::TripleSingle : LexState::TripleDouble; emit(p, p + 3, Style::String); p += 3; continue;
        }
        if (lang == Language::CLike && s[p] == '`') { inTemplate = true; ++p; emit(begin, p, Style::String); continue; }
        if (!interpolations.empty() && s[p] == '{') { if (interpolations.back() < 255) ++interpolations.back(); ++p; continue; }
        if (!interpolations.empty() && s[p] == '}') {
            if (interpolations.back()) --interpolations.back();
            else { interpolations.pop_back(); inTemplate = true; emit(p, p + 1, Style::Keyword); }
            ++p; continue;
        }
        if (s[p] == '\'' || s[p] == '"') {
            const char quote = s[p++];
            while (p < s.size()) { if (s[p] == '\\') p = std::min(p + 2, s.size()); else if (s[p++] == quote) break; }
            emit(begin, p, Style::String); continue;
        }
        if (std::isdigit(static_cast<unsigned char>(s[p]))) {
            while (p < s.size() && (std::isalnum(static_cast<unsigned char>(s[p])) || s[p] == '.' || s[p] == '_')) ++p;
            emit(begin, p, Style::Number); continue;
        }
        if (std::isalpha(static_cast<unsigned char>(s[p])) || s[p] == '_') {
            while (p < s.size() && (std::isalnum(static_cast<unsigned char>(s[p])) || s[p] == '_')) ++p;
            std::string word = "|" + std::string(s.substr(begin, p - begin)) + "|";
            // A PHP $variable named like a keyword ($this aside) stays plain text.
            if (php) {
                std::transform(word.begin(), word.end(), word.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                const bool variable = begin > 0 && s[begin - 1] == '$' && word != "|this|";
                emit(begin, p, !variable && phpKeywords.find(word) != std::string_view::npos ? Style::Keyword : Style::Text); continue;
            }
            emit(begin, p, keywords.find(word) != std::string_view::npos ? Style::Keyword : Style::Text); continue;
        }
        ++p;
    }
    // An unclosed block comment inside ${...} drops the template stack.
    if (state != LexState::Normal) return;
    if (interpolations.empty()) { if (inTemplate) state = LexState::Backtick; return; }
    state = static_cast<LexState>(0x80 | (std::min<size_t>(interpolations.size(), 8) - 1) << 4 | (inTemplate ? 8 : std::min<uint8_t>(interpolations.back(), 7)));
}
std::string_view Document::line(size_t row) const {
    if (row >= lines.size()) return {};
    const size_t start = lines[row];
    size_t end = row + 1 < lines.size() ? lines[row + 1] - 1 : text.size();
    if (end > start && text[end - 1] == '\r') --end;
    return std::string_view(text).substr(start, end - start);
}
void indexDocument(Document& d) {
    d.lines.clear(); d.states.clear(); d.maxColumns = 0;
    d.lines.push_back(0);
    for (size_t p = 0; p < d.text.size(); ++p) if (d.text[p] == '\n') d.lines.push_back(static_cast<uint32_t>(p + 1));
    LexState state = LexState::Normal;
    d.states.reserve(d.lines.size());
    for (size_t row = 0; row < d.lines.size(); ++row) {
        auto line = d.line(row); d.states.push_back(state); lexLine(line, d.language, state);
        uint32_t col = 0;
        for (size_t p = 0; p < line.size() && col < maxLineColumns;) { auto c = decodeUtf8(line, p); col += c == '\t' ? 4 - col % 4 : std::max(1, cellWidth(c)); }
        d.maxColumns = std::max(d.maxColumns, col);
    }
}
}
