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
// Tree headings indent a file under directory rows by its directory depth.
struct DiffFile { size_t row = 0; std::string path; uint32_t depth = 0; };
// A directory row repeats the next file's heading line, so it moves with that
// file through Split/Inline mapping, context filtering and search.
struct DiffDirectory { size_t row = 0; std::string name; uint32_t depth = 0; };
struct DiffDocument {
    Document patch;
    std::vector<DiffRow> rows;
    // File boundaries in split-row order, separate from other metadata headings.
    std::vector<DiffFile> files;
    // Directory heading rows in split-row order, present only after treeDiffFiles.
    std::vector<DiffDirectory> directories;
    bool tree = false;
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
    const DiffDirectory* directoryForRow(size_t index, bool inlineView) const;
    // The file a pinned header names: a directory row belongs to the next file.
    const DiffFile* headerFileForRow(size_t index, bool inlineView) const;
    // Pinned header rows for a file: its directories plus its filename in a tree.
    size_t headerRows(const DiffFile& file) const { return tree ? file.depth + 1 : 1; }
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
// Show file headings as a tree: insert a heading row for each directory that
// differs from the previous file's and indent filenames by their depth. Apply
// after ordering/hiding files and before limiting context.
void treeDiffFiles(DiffDocument& document);
// Limit a read-only comparison to changes and nearby unchanged source lines.
// Apply after ordering/hiding files. Keep the full patch and its lexer states
// so omitted lines do not change highlighting, source numbers or byte offsets.
void limitDiffContext(DiffDocument& document, size_t context = 3);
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
