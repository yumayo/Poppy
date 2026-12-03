#include "text_search.h"
#include "text.h"
#include <algorithm>
#include <utility>

namespace poppy {
unsigned char LiteralPattern::fold(unsigned char ch) const {
    return !matchCase_ && ch >= 'A' && ch <= 'Z' ? ch + ('a' - 'A') : ch;
}
void LiteralPattern::assign(std::string query, bool matchCase) {
    matchCase_ = matchCase;
    query_ = std::move(query);
    for (auto& ch : query_) ch = static_cast<char>(fold(static_cast<unsigned char>(ch)));
    prefix_.assign(query_.size(), 0);
    for (size_t i = 1, matched = 0; i < query_.size(); ++i) {
        while (matched && query_[i] != query_[matched]) matched = prefix_[matched - 1];
        if (query_[i] == query_[matched]) ++matched;
        prefix_[i] = matched;
    }
}
std::optional<TextMatch> LiteralPattern::next(std::string_view text, TextSearchCursor& cursor, size_t byteBudget, bool overlapping) const {
    if (empty()) { cursor = {text.size(), 0}; return {}; }
    const size_t end = cursor.offset + std::min(byteBudget, text.size() - std::min(cursor.offset, text.size()));
    while (cursor.offset < end) {
        const auto ch = static_cast<char>(fold(static_cast<unsigned char>(text[cursor.offset++])));
        while (cursor.matched && ch != query_[cursor.matched]) cursor.matched = prefix_[cursor.matched - 1];
        if (ch == query_[cursor.matched]) ++cursor.matched;
        if (cursor.matched == query_.size()) {
            cursor.matched = overlapping ? prefix_.back() : 0;
            return TextMatch{cursor.offset - query_.size(), cursor.offset};
        }
    }
    return {};
}
bool LiteralPattern::consume(unsigned char ch, size_t& matched) const {
    if (empty()) return false;
    const auto value = static_cast<char>(fold(ch));
    while (matched && value != query_[matched]) matched = prefix_[matched - 1];
    if (value == query_[matched]) ++matched;
    if (matched != query_.size()) return false;
    matched = 0; return true;
}
void TextSearch::query(std::string text, bool matchCase) {
    pattern_.assign(std::move(text), matchCase);
    start(0);
}
void TextSearch::start(size_t origin, bool backwards) {
    cursor_ = {}; first_.reset(); last_.reset(); current_.reset();
    origin_ = origin; backwards_ = backwards; count_ = ordinal_ = 0;
    ready_ = pattern_.empty();
}
bool TextSearch::step(std::string_view text, size_t byteBudget, const std::function<bool(TextMatch)>& accept) {
    if (ready_) return true;
    const size_t end = cursor_.offset + std::min(byteBudget, text.size() - std::min(cursor_.offset, text.size()));
    while (cursor_.offset < end) {
        const auto match = pattern_.next(text, cursor_, end - cursor_.offset, static_cast<bool>(accept));
        if (!match) break;
        if (accept && !accept(*match)) continue;
        cursor_.matched = 0; // Only accepted matches consume their full range.
        ++count_; last_ = match;
        if (!first_) first_ = match;
        if (backwards_ ? match->begin < origin_ : !current_ && match->begin >= origin_) {
            current_ = match; ordinal_ = count_;
        }
    }
    if (cursor_.offset >= text.size()) {
        ready_ = true;
        if (!current_ && count_) {
            current_ = backwards_ ? last_ : first_;
            ordinal_ = backwards_ ? count_ : 1;
        }
    }
    return ready_;
}
std::string RegexPattern::assign(const std::string& query, bool matchCase) {
    regex_.reset();
    if (query.empty()) return "Enter a regular expression.";
    std::wstring wide; size_t p = 0;
    while (p < query.size()) {
        const auto ch = decodeUtf8(query, p);
        if constexpr (sizeof(wchar_t) == 2) {
            if (ch > 0xffff) { wide += static_cast<wchar_t>(0xd800 + ((ch - 0x10000) >> 10)); wide += static_cast<wchar_t>(0xdc00 + ((ch - 0x10000) & 0x3ff)); continue; }
        }
        wide += static_cast<wchar_t>(ch);
    }
    try {
        auto flags = std::regex_constants::ECMAScript | std::regex_constants::optimize;
        if (!matchCase) flags |= std::regex_constants::icase;
        regex_ = std::make_shared<const std::wregex>(wide, flags);
    } catch (const std::regex_error& error) { return std::string("Invalid regular expression: ") + error.what(); }
    return {};
}
bool RegexPattern::segment(std::string_view text, bool continued, bool more, const std::function<bool(const RegexMatch&)>& found) const {
    if (!regex_ || text.empty()) return true;
    // bytes[i]/columns[i] map a UTF-16/32 index to the UTF-8 offset and scalar
    // column. A low surrogate maps to its scalar's end.
    std::wstring wide; std::vector<size_t> bytes, columns; size_t column = 0;
    for (size_t p = 0; p < text.size(); ++column) {
        const size_t before = p; const auto ch = decodeUtf8(text, p);
        bytes.push_back(before); columns.push_back(column);
        if (sizeof(wchar_t) == 2 && ch > 0xffff) {
            wide += static_cast<wchar_t>(0xd800 + ((ch - 0x10000) >> 10)); wide += static_cast<wchar_t>(0xdc00 + ((ch - 0x10000) & 0x3ff));
            bytes.push_back(p); columns.push_back(column + 1);
        } else wide += static_cast<wchar_t>(ch);
    }
    bytes.push_back(text.size()); columns.push_back(column);
    auto flags = std::regex_constants::match_default;
    if (continued) flags |= std::regex_constants::match_not_bol | std::regex_constants::match_not_bow;
    if (more) flags |= std::regex_constants::match_not_eol | std::regex_constants::match_not_eow;
    try {
        for (std::wcregex_iterator it(wide.data(), wide.data() + wide.size(), *regex_, flags), end; it != end; ++it) {
            const auto begin = static_cast<size_t>(it->position()), finish = begin + static_cast<size_t>(it->length());
            if (begin == finish || bytes[begin] == bytes[finish]) continue;
            if (!found({bytes[begin], bytes[finish], columns[begin]})) return false;
        }
    } catch (const std::regex_error&) {} // error_complexity/error_stack: skip this segment.
    return true;
}
bool RegexPattern::line(std::string_view text, const std::function<bool(const RegexMatch&)>& found) const {
    if (!text.empty() && text.back() == '\r') text.remove_suffix(1);
    size_t start = 0, startColumn = 0, column = 0;
    for (size_t p = 0; p <= text.size();) {
        if (p < text.size()) {
            size_t next = p; decodeUtf8(text, next);
            if (next - start <= segmentBytes) { p = next; ++column; continue; }
        }
        const bool more = p < text.size();
        if (!segment(text.substr(start, p - start), start != 0, more, [&](const RegexMatch& match) {
                return found({start + match.begin, start + match.end, startColumn + match.column}); })) return false;
        if (!more) break;
        start = p; startColumn = column;
    }
    return true;
}
}
