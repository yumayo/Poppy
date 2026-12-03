#pragma once
#include <functional>
#include <memory>
#include <regex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace poppy {
struct TextMatch { size_t begin = 0, end = 0; };
struct TextSearchCursor { size_t offset = 0, matched = 0; };

// UTF-8 literal matching. Case folding applies to ASCII; other bytes are exact.
// A cursor can cross work slices without copying the text.
class LiteralPattern {
public:
    void assign(std::string query, bool matchCase = false);
    bool empty() const { return query_.empty(); }
    bool consume(unsigned char ch, size_t& matched) const;
    std::optional<TextMatch> next(std::string_view text, TextSearchCursor& cursor, size_t byteBudget, bool overlapping = false) const;
private:
    unsigned char fold(unsigned char ch) const;
    std::string query_;
    std::vector<size_t> prefix_;
    bool matchCase_ = false;
};

// ECMAScript regular expressions, matched within single lines. Lines longer
// than segmentBytes are searched in consecutive segments, which bounds the
// stack used by the recursive standard matcher. Offsets are UTF-8 bytes and
// columns are zero-based Unicode scalars, both relative to the searched text.
struct RegexMatch { size_t begin = 0, end = 0, column = 0; };
class RegexPattern {
public:
    static constexpr size_t segmentBytes = 1024;
    // Returns the syntax error, or an empty string when the query compiled.
    std::string assign(const std::string& query, bool matchCase);
    bool empty() const { return !regex_; }
    // One segment of a line, without line breaks. continued: earlier text of
    // the same line precedes it; more: the line continues after it.
    bool segment(std::string_view text, bool continued, bool more, const std::function<bool(const RegexMatch&)>& found) const;
    // A whole line without its '\n', segmented the same way as ContentScanner.
    bool line(std::string_view text, const std::function<bool(const RegexMatch&)>& found) const;
private:
    std::shared_ptr<const std::wregex> regex_;
};

// Keeps a count and a navigation target, never an array of all occurrences.
// Call step on one stable document revision; restart after any edit.
class TextSearch {
public:
    void query(std::string text, bool matchCase = false);
    void start(size_t origin, bool backwards = false);
    bool step(std::string_view text, size_t byteBudget, const std::function<bool(TextMatch)>& accept = {});
    bool ready() const { return ready_; }
    size_t count() const { return count_; }
    size_t ordinal() const { return ordinal_; }
    const std::optional<TextMatch>& current() const { return current_; }
    const LiteralPattern& pattern() const { return pattern_; }
private:
    LiteralPattern pattern_;
    TextSearchCursor cursor_;
    std::optional<TextMatch> first_, last_, current_;
    size_t origin_ = 0, count_ = 0, ordinal_ = 0;
    bool backwards_ = false, ready_ = true;
};
}
