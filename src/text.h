#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace poppy {
enum class Language : uint8_t { Plain, CLike, Python, Shell, Json, Config, Diff, Php, Hex };
enum class Style : uint8_t { Text, Keyword, String, Comment, Number, Removed };
enum class LexState : uint8_t { Normal, BlockComment, TripleSingle, TripleDouble, Backtick };
struct Token { size_t begin, end; Style style; };
struct Document {
    std::string text;
    std::vector<uint32_t> lines;
    std::vector<LexState> states;
    Language language = Language::Plain;
    std::string encoding = "UTF-8";
    uint32_t maxColumns = 0;
    // Large-file windows are partial, read-only documents. Their line numbers
    // come from a separate file line index (see FileLineIndex).
    bool tail = false;
    uint64_t tailOffset = 0, tailEndOffset = 0, fileBytes = 0;
    // Newlines between tailOffset's line index chunk and tailOffset, or UINT64_MAX.
    uint64_t tailChunkLines = UINT64_MAX;
    std::string_view line(size_t row) const;
};
constexpr size_t maxFileBytes = 16 * 1024 * 1024;
constexpr size_t maxLineColumns = 8192;
Language languageFor(std::string extension);
// Extensions Poppy knows as text: highlighted languages, tables, markup and
// plain-text documents. Other files are checked for binary content first.
bool registeredTextExtension(std::string extension);
// NUL bytes, or more than 10% control bytes / invalid UTF-8 in the first 64 KiB.
// UTF-16 files with a byte order mark are left to decodeText.
bool looksBinary(std::string_view bytes);
// UTF-8 text with NUL and invalid bytes shown as U+FFFD. Fails over maxFileBytes.
bool lossyText(std::string_view bytes, std::string& text, std::string& error);
// The binary view shows at most this many bytes of a file.
constexpr size_t maxHexDumpBytes = 2 * 1024 * 1024;
// Rows of 16 bytes: offset, hex bytes and printable ASCII. base is the file
// offset of bytes[0]. A final note names the shown range of a partial view.
std::string hexDump(std::string_view bytes, uint64_t base, uint64_t fileBytes);
bool decodeText(std::string bytes, std::string& text, std::string& encoding, std::string& error);
void indexDocument(Document& document);
void lexLine(std::string_view line, Language language, LexState& state, std::vector<Token>* tokens = nullptr);
// Invalid UTF-8 consumes one byte and yields U+FFFD. A truncated sequence consumes zero bytes.
char32_t decodeUtf8(std::string_view text, size_t& position, bool final = true);
void appendUtf8(std::string& text, char32_t codepoint);
int cellWidth(char32_t codepoint);
}
