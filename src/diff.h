#pragma once
#include "text.h"
#include <optional>

namespace poppy {
// A zero line number is an empty cell on that side of the comparison.
struct DiffLine {
    uint32_t row = 0, number = 0;
    Language language = Language::Plain;
    // Lexer state at the start of this source line, independently for each side.
    LexState state = LexState::Normal;
};
struct DiffRow { DiffLine before, after; bool changed = false; uint32_t heading = 0; };
struct DiffFile { size_t row = 0; std::string path; };
struct DiffDocument {
    Document patch;
    std::vector<DiffRow> rows;
    // File boundaries in split-row order, separate from other metadata headings.
    std::vector<DiffFile> files;
    // Title headings: each file heading spans titleRows rows for a larger title.
    bool titles = false;
    static constexpr size_t titleRows = 2;
    // Split row index * 2, plus 1 for its added line. Context appears once.
    std::vector<uint32_t> inlineOrder;
    uint32_t maxColumns = 0;
    // Editable comparisons retain every working line, including the EOF caret
    // row. These maps translate patch selections to real file byte offsets.
    struct WorkingLine { size_t patch, file, length; };
    std::vector<WorkingLine> workingLines;
    std::optional<size_t> workingOffset(size_t patchOffset) const;
    size_t patchOffset(size_t fileOffset) const;
    std::string_view line(DiffLine source) const;
    size_t offset(DiffLine source) const;
    size_t rowCount(bool inlineView) const { return inlineView ? inlineOrder.size() : rows.size(); }
    DiffRow displayRow(size_t index, bool inlineView) const;
    const DiffFile* fileForRow(size_t index, bool inlineView) const;
    size_t rowForLine(DiffLine source, bool after, bool inlineView) const;
    // Maps a visible text range in the patch to an inline row, excluding metadata and +/- prefixes.
    std::optional<size_t> inlineRowForText(size_t begin, size_t end) const;
    size_t mapRow(size_t index, bool fromInline, bool toInline, bool after) const;
    std::string selectedText(bool after, size_t start, size_t end, bool inlineView = false) const;
};
// File headings include metadata; fileDetails keeps metadata without filenames.
void indexDiff(DiffDocument& document, bool fileHeadings = false, bool fileDetails = false);
// Reorder complete file patches in a document indexed with file headings.
// Paths absent from the requested order remain at the end in their input order.
void orderDiffFiles(DiffDocument& document, const std::vector<std::string>& paths);
// Remove complete file patches, including headings and metadata, then reindex.
void hideDiffFiles(DiffDocument& document, const std::vector<std::string>& paths);
// Repeat each file heading row so it spans titleRows rows, room for a larger
// bold title. Apply after ordering/hiding files.
void titleDiffFiles(DiffDocument& document);
// Limit a read-only comparison to changes and nearby unchanged source lines.
// Apply after ordering/hiding files. Keep the full patch and its lexer states
// so omitted lines do not change highlighting, source numbers or byte offsets.
void limitDiffContext(DiffDocument& document, size_t context = 3);
// Which side of a comparison's changed lines to show. Unchanged lines and
// headings remain; a one-sided view keeps the other side's replaced lines out.
enum class DiffSide { Both, Before, After };
void filterDiffSide(DiffDocument& document, DiffSide side);
// Keep one file's rows, from its heading to the next file's heading.
void selectDiffFile(DiffDocument& document, size_t file);
// First Inline row whose patch line is at or after patchRow, for keeping a
// position while rows are added or removed. Returns the row count if none.
size_t inlineRowAtPatch(const DiffDocument& document, size_t patchRow);
// The patch line shown by an Inline row (a heading's own line).
size_t inlinePatchRow(const DiffDocument& document, size_t index);
DiffDocument workingDiff(const Document& before, const Document& after);
// One flag per working line, using the same alignment as the editable diff.
// Deleted lines have no working row; unchanged EOF caret rows stay unmarked.
// Optional overview ranges use working line boundaries [begin, end).
// An empty range marks a deletion at that boundary, including EOF.
struct LineChange { size_t begin = 0, end = 0; };
// Added/replaced lines in a complete single-file revision, using the patch's
// after-side line numbers. Omitted context and deleted lines stay unmarked.
std::vector<LineChange> revisionAddedLines(const DiffDocument& changes, size_t lineCount);
std::vector<bool> changedWorkingLines(const Document& before, const Document& after, std::vector<LineChange>* ranges = nullptr);
// Contiguous changed display rows [begin, end), excluding file/metadata headings.
// Split replacements use the added/modified color; removal-only rows use red.
struct DiffChange { size_t begin = 0, end = 0; bool removed = false; };
std::vector<DiffChange> changedDiffRows(const DiffDocument& document, bool inlineView);
}
