#pragma once
#include <string>
#include <string_view>
#include <vector>

namespace poppy {
// A detected URL as a half-open range of positions in the scanned text.
struct TerminalLinkRange { size_t begin = 0, end = 0; };
// Detect only explicit HTTP(S) URLs. Unsafe characters and malformed escapes
// terminate the URL; an invalid authority or an oversized URL is rejected.
// Ranges are ordered and never overlap.
std::vector<TerminalLinkRange> terminalLinks(std::u32string_view text);
// The URL that terminalLinks reports at position, or empty.
// Coordinates refer to displayed cells, including wide-character continuations.
std::string terminalLinkAt(std::u32string_view text, size_t position);
}
