#include "diff.h"
#include "diff_layout.h"
#include "git_history.h"
#include "edit_buffer.h"
#include "change_marks.h"
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <utility>

using namespace poppy;
namespace {
void check(bool condition, const char* message) { if (!condition) throw std::runtime_error(message); }
Document sourceDocument(std::string text) {
    Document document; document.text = std::move(text); document.language = Language::CLike; indexDocument(document); return document;
}
void revisionHighlights() {
    DiffDocument diff;
    diff.patch.text = "diff --git a/file.cpp b/file.cpp\n--- a/file.cpp\n+++ b/file.cpp\n"
        "@@ -10,3 +10,4 @@\n context\n-old\n+new\n+extra\n tail\n"
        "@@ -30,2 +31 @@\n-removed\n context\n"
        "@@ -50 +51 @@\n-old\n+日本😀\n\\ No newline at end of file\n";
    indexDiff(diff, false, true);
    const auto ranges = revisionAddedLines(diff, 51);
    check(ranges.size() == 2 && ranges[0].begin == 10 && ranges[0].end == 12 && ranges[1].begin == 50 && ranges[1].end == 51,
        "Revision highlights lost after-side line numbers or marked omitted context/deletions");
    check(revisionAddedLines(diff, 0).empty(), "An empty revision acquired line highlights");
    diff.patch.text = "@@ -1,2 +1 @@\n same\n-deleted\n"; indexDiff(diff);
    check(revisionAddedLines(diff, 2).empty(), "A removal-only revision acquired a red or green line range");
    diff.patch.text = untrackedPatch("file.cpp", "first\n\nlast\n"); indexDiff(diff);
    const auto added = revisionAddedLines(diff, 4);
    check(added.size() == 1 && added[0].begin == 0 && added[0].end == 3,
        "A new revision missed empty added lines or highlighted the EOF caret row");
    diff.patch.text = "diff --git a/old.cpp b/new.cpp\nsimilarity index 100%\nrename from old.cpp\nrename to new.cpp\n";
    indexDiff(diff, false, true);
    check(revisionAddedLines(diff, 40).empty(), "A rename-only revision marked unchanged content");
}
void editorLineChanges() {
    struct Case { std::string before, after; std::vector<bool> changed; };
    const std::vector<Case> cases{
        {"head\nold\ntail", "head\nnew\ntail", {false, true, false}},
        {"head\ntail\n", "head\nadded\ntail\n", {false, true, false, false}},
        {"head\nremoved\ntail\n", "head\ntail\n", {false, false, false}},
        {"head\r\nold\r\n日本😀", "head\r\n新規😀\r\n日本😀", {false, true, false}},
        {"head\r\ntail\r\n", "head\ntail\n", {false, false, false}},
        {"", "new\nfile\n", {true, true, false}},
        {"", "\nnew\n", {true, true, false}},
        {"", "new", {true}},
        {"", "", {false}},
        {"head\ntail", "", {true}},
        {"same\nold\nsame\nold\nend", "same\nnew\nsame\nnew\nend", {false, true, false, true, false}}
    };
    for (const auto& test : cases)
        check(changedWorkingLines(sourceDocument(test.before), sourceDocument(test.after)) == test.changed,
            "Editor line backgrounds marked unchanged/deleted rows or missed additions/replacements");
    auto buffer = EditBuffer{}; buffer.document = sourceDocument("head\nold\ntail"); buffer.initialize(buffer.document.text);
    const auto before = buffer.document;
    check(buffer.replace(5, 8, "new\nextra"), "Cannot edit line-background fixture");
    const auto changed = changedWorkingLines(before, buffer.document);
    check(changed == std::vector<bool>({false, true, true, false}), "An unsaved multiline edit lost its changed rows");
    size_t anchor = 0, caret = 0;
    check(buffer.undo(anchor, caret) && changedWorkingLines(before, buffer.document) == std::vector<bool>({false, false, false}), "Undo left stale changed rows");
    check(buffer.redo(anchor, caret) && changedWorkingLines(before, buffer.document) == changed, "Redo did not restore changed rows");
    check(changedWorkingLines(buffer.document, buffer.document) == std::vector<bool>({false, false, false, false}), "Refreshing HEAD after a commit retained changed rows");
}
void editorChangeMarks() {
    struct Case { std::string before, after; std::vector<LineChange> ranges; };
    const std::vector<Case> cases{
        {"head\nold\ntail", "head\nnew\ntail", {{1, 2}}},
        {"head\ntail\n", "head\nadded\ntail\n", {{1, 2}}},
        {"head\nremoved\ntail\n", "head\ntail\n", {{1, 1}}},
        {"removed\nhead", "head", {{0, 0}}},
        {"head\nremoved", "head", {{1, 1}}},
        {"head\nremoved\n", "head\n", {{1, 1}}},
        {"head\nold\nremoved\ntail", "head\nnew\ntail", {{1, 2}, {2, 2}}},
        {"", "new\nfile\n", {{0, 2}}},
        {"", "new", {{0, 1}}},
        {"", "\n", {{0, 1}}},
        {"head\ntail", "", {{0, 0}}},
        {"head\ntail\n", "", {{0, 0}}},
        {"", "", {}},
        {"same\nold\nsame\nold\nend", "same\nnew\nsame\nnew\nend", {{1, 2}, {3, 4}}},
        {"日本😀\r\nold\r\n", "日本😀\r\n新規\r\n", {{1, 2}}}
    };
    for (const auto& test : cases) {
        std::vector<LineChange> ranges{{999, 999}};
        changedWorkingLines(sourceDocument(test.before), sourceDocument(test.after), &ranges);
        check(ranges.size() == test.ranges.size(), "Git overview missed a change or retained stale ranges");
        for (size_t i = 0; i < ranges.size(); ++i)
            check(ranges[i].begin == test.ranges[i].begin && ranges[i].end == test.ranges[i].end,
                "Git overview used the wrong working line boundary for an addition/deletion");
    }
    const auto verify = [](ChangeMark mark, double top, double bottom) {
        check(std::abs(mark.top - top) < 1e-9 && std::abs(mark.bottom - bottom) < 1e-9, "Git overview projection lost its position, extent or minimum height");
    };
    verify(changeMark(50, 60, 100, 34, 234, 3), 134, 154);
    verify(changeMark(0, 1, 1000000, 0, 200, 3), 0, 3);
    verify(changeMark(1000000, 1000000, 1000000, 34, 234, 3), 231, 234);
    verify(changeMark(2, 3, 10, 0, 200, 3), 40, 60); // short document / full viewport
    verify(changeMark(999, 999, 3, 0, 2, 6), 0, 2);
    verify(changeMark(0, 1, 0, 34, 234, 3), 34, 34);
    verify(changeMark(0, 1, 10, 34, 34, 3), 34, 34);
    // The projection stays proportional within the supplied marker track.
    verify(changeMark(5000, 5044, 20000, 17, 850, 3), 225.25, 228.25);
    verify(changeMark(5200, 5201, 20000, 17, 850, 3), 233.58, 236.58);
    verify(changeMark(5000, 10000, 20000, 17, 850, 3), 225.25, 433.5);
    verify(changeMark(20000, 20000, 20000, 17, 850, 3), 847, 850);
    verify(changeMark(5000, 5044, 20000, 34, 1700, 6), 450.5, 456.5);
    verify(changeMark(4999, 5000, 20000, 17, 40, 6), 22.74885, 28.74885);
    // The same logical change grows and moves with wrapping, including an EOF
    // deletion after the last source line. No source rescanning is needed.
    const auto document = sourceDocument("head\nabcdefghijkl\ntail");
    TextLayout layout;
    for (int columns : {4, 8, 80}) {
        layout.build(document, columns);
        const auto begin = layout.lineStart(1), end = layout.lineStart(2);
        check(end - begin == wrappedLineRows(document.line(1), columns) && layout.lineStart(3) == layout.rows(),
            "Git overview did not include all wrapped continuations or the EOF boundary");
        const auto mark = changeMark(begin, end, layout.rows(), 0, 400, 3);
        check(std::abs(mark.top - begin * 400.0 / layout.rows()) < 1e-9 && mark.bottom > mark.top,
            "Resizing or changing wrapping left a Git overview at its old position");
    }
    EditBuffer buffer; buffer.document = sourceDocument("head\nremoved\ntail"); buffer.initialize(buffer.document.text);
    const auto before = buffer.document;
    std::vector<LineChange> ranges;
    check(buffer.replace(5, 13, ""), "Cannot delete the overview fixture line");
    changedWorkingLines(before, buffer.document, &ranges);
    check(ranges.size() == 1 && ranges[0].begin == 1 && ranges[0].end == 1, "Unsaved deletion is absent from the overview");
    size_t anchor = 0, caret = 0;
    check(buffer.undo(anchor, caret), "Cannot undo the overview fixture deletion");
    changedWorkingLines(before, buffer.document, &ranges);
    check(ranges.empty(), "Undo left a stale deletion mark");
    check(buffer.redo(anchor, caret), "Cannot redo the overview fixture deletion");
    changedWorkingLines(before, buffer.document, &ranges);
    check(ranges.size() == 1, "Redo lost its deletion mark");
    changedWorkingLines(buffer.document, buffer.document, &ranges);
    check(ranges.empty(), "Updating HEAD retained old overview marks");
}
void expandedChangeMarks() {
    const ChangeMarkViewport viewport{5000, 5044, 20};
    const auto visible = changeMark(5000, 5044, 20000, 17, 850, 3, viewport);
    check(std::abs(visible.bottom - visible.top - 20) < 1e-9,
        "The visible rows did not expand to the minimum thumb height");
    const auto shortFile = changeMark(2, 3, 10, 0, 200, 3, {0, 10, 200});
    check(shortFile.top == 40 && shortFile.bottom == 60, "A full viewport changed a short document's projection");
    const auto all = changeMark(0, 20000, 20000, 17, 850, 3, viewport);
    check(all.top == 17 && all.bottom == 850, "A change spanning the viewport lost its outside extent");
    for (const int track : {2, 3, 20, 21, 23}) {
        const auto eof = changeMark(20000, 20000, 20000, 17, 17 + track, 6, {5000, 5044, std::min(20, track)});
        check(eof.top >= 17 && eof.bottom == 17 + track && eof.bottom > eof.top,
            "An EOF deletion disappeared from a short track");
    }
    // The former implementation reused rounded thumb coordinates, making
    // every outside marker oscillate by a pixel as the thumb advanced.
    // Sweep every scroll position, also with a partial row/sticky filename.
    for (const int scale : {1, 2, 3}) for (const size_t page : {size_t{44}, size_t{45}}) {
        for (const size_t sticky : {size_t{0}, size_t{1}}) for (const size_t count : {size_t{0}, size_t{1}, size_t{10}, size_t{100}}) {
            const size_t rows = 20000, begin = 5200, end = begin + count;
            const int top = 17 * scale, bottom = 850 * scale;
            auto previous = changeMark(begin, end, rows, top, bottom, 3 * scale, {sticky, sticky + page, 20 * scale});
            for (size_t position = 1; position <= rows - page; ++position) {
                const size_t first = std::min(position + sticky, rows - page);
                const size_t previousFirst = std::min(position - 1 + sticky, rows - page);
                const auto mark = changeMark(begin, end, rows, top, bottom, 3 * scale, {first, first + page, 20 * scale});
                check(mark.top >= top && mark.bottom <= bottom && mark.bottom > mark.top,
                    "An expanded marker escaped or disappeared from its track");
                check(mark.top <= previous.top + 1e-9 && mark.bottom <= previous.bottom + 1e-9,
                    "Scrolling forward reversed an expanding marker's motion");
                if (end <= previousFirst || begin >= first + page)
                    check(mark.top == previous.top && mark.bottom == previous.bottom,
                        "An outside marker moved or resized while another marker was magnified");
                previous = mark;
            }
        }
    }
    // Fractional positions retain exact DPI scaling instead of rounding each
    // edge separately and alternating the height between adjacent pixels.
    const auto normal = changeMark(5010, 5020, 20000, 17, 850, 3, viewport);
    for (const int scale : {2, 3}) {
        const auto scaled = changeMark(5010, 5020, 20000, 17 * scale, 850 * scale, 3 * scale, {5000, 5044, 20 * scale});
        check(std::abs(scaled.top - normal.top * scale) < 1e-9 && std::abs(scaled.bottom - normal.bottom * scale) < 1e-9,
            "DPI scaling changed an expanded marker's fractional position or height");
    }
}
void changeMarkCenterVisibility() {
    ChangeMarkVisibility viewport{5000, 5044, 220, 240};
    const auto mask = viewport.mask();
    check(mask.top == 225 && mask.bottom == 235, "The center guard does not match the middle half of the thumb");
    // Magnification keeps normal offscreen marks outside the center guard:
    // they remain visible rather than disappearing as the thumb approaches.
    for (const auto range : {LineChange{0, 1}, LineChange{4990, 4991}, LineChange{5044, 5045}, LineChange{19999, 20000}}) {
        const auto mark = changeMark(range.begin, range.end, 20000, 17, 850, 3, {5000, 5044, 20});
        check(mark.bottom <= mask.top || mark.top >= mask.bottom,
            "Magnification left an offscreen change in the center guard");
    }
    viewport.include(5010, 5011);
    check(viewport.mask().top == viewport.mask().bottom, "A visible highlighted change lost its center markers");
    viewport.include(5100, 5101);
    check(viewport.mask().top == viewport.mask().bottom, "An offscreen range hid a previously included visible change");
    for (const auto range : {LineChange{4999, 5000}, LineChange{5044, 5100}, LineChange{5022, 5022}}) {
        ChangeMarkVisibility outside{5000, 5044, 220, 240};
        outside.include(range.begin, range.end);
        check(outside.mask().top < outside.mask().bottom, "An adjacent or deletion-only range incorrectly counted as highlighted text");
    }
    ChangeMarkVisibility sticky{5001, 5044, 220, 240};
    sticky.include(5000, 5001);
    check(sticky.mask().top < sticky.mask().bottom, "A row hidden by the sticky filename unmasked center markers");
    sticky.include(5043, 5045);
    check(sticky.mask().top == sticky.mask().bottom, "A partially visible bottom change kept center markers masked");
    check(ChangeMarkVisibility{0, 44, 0, 0}.mask().bottom == 0, "A hidden scrollbar acquired a center mask");
}
void editableComparisons() {
    const auto verify = [](const Document& before, const Document& after) {
        const auto diff = workingDiff(before, after);
        check(diff.files.empty(), "An editable single-file diff retained a sticky filename");
        const auto changed = changedWorkingLines(before, after);
        size_t old = 0, current = 0;
        for (const auto& row : diff.rows) {
            check(!row.heading, "An editable single-file diff retained a filename row");
            if (row.before.number) {
                check(row.before.number == ++old && diff.line(row.before) == before.line(old - 1), "Working diff lost or reordered original source lines");
                check(row.before.state == before.states[old - 1], "Original multiline lexer state changed");
                if (!row.after.number || row.changed) check(!diff.workingOffset(diff.offset(row.before)), "Removed source became editable");
            }
            if (row.after.number) {
                check(row.after.number == ++current && diff.line(row.after) == after.line(current - 1), "Working diff lost or reordered working source lines");
                check(changed[current - 1] == row.changed, "Editor and diff changed-line alignment disagree");
                check(row.after.state == after.states[current - 1], "Working multiline lexer state changed");
                const auto line = after.line(current - 1);
                for (size_t byte = 0; byte <= line.size(); ++byte) {
                    const auto patch = diff.offset(row.after) + byte, file = after.lines[current - 1] + byte;
                    check(diff.workingOffset(patch) == file && diff.patchOffset(file) == patch, "Editable byte positions failed to round-trip");
                }
                for (const bool inlineView : {false, true}) {
                    const auto displayed = diff.displayRow(diff.rowForLine(row.after, true, inlineView), inlineView);
                    check(displayed.after.number == current, "Working caret lost its row when switching layouts");
                }
            }
            if (!row.changed && row.before.number && row.after.number) check(before.line(old - 1) == after.line(current - 1), "Different lines were marked unchanged");
        }
        check(old == before.lines.size() && current == after.lines.size(), "Working comparisons must retain the entire source and EOF caret row");
        check(!diff.workingOffset(0), "The patch prefix became editable");
    };
    for (const auto& before : {"", "a", "a\n", "a\r\nb\r\n", "a\nb\nc", "/* old\ncomment */\n"})
        for (const auto& after : {"", "a", "a\n", "\nnew\n", "new\na\nb\nc\n", "a\r\n日本😀\r\nb", "/* new\ncomment */\n"})
            verify(sourceDocument(before), sourceDocument(after));
    // Repeated lines and edits far apart exercise Myers backtracking, rather
    // than only the common prefix/suffix fast path.
    uint32_t random = 17;
    for (int fixture = 0; fixture < 100; ++fixture) {
        std::string before, after;
        for (int row = 0; row < 35; ++row) {
            random = random * 1664525u + 1013904223u;
            before += std::to_string(random % 5) + "\n";
            random = random * 1664525u + 1013904223u;
            after += std::to_string(random % 5) + "\n";
        }
        verify(sourceDocument(before), sourceDocument(after));
    }
    std::string largeBefore, largeAfter;
    for (int row = 0; row < 1000; ++row) { largeBefore += "old " + std::to_string(row) + "\n"; largeAfter += "new " + std::to_string(row) + "\n"; }
    verify(sourceDocument(largeBefore), sourceDocument(largeAfter));

    EditBuffer buffer; buffer.document = sourceDocument("keep\r\n日本😀\r\nend"); buffer.initialize(buffer.document.text);
    const auto before = sourceDocument("keep\r\nold\r\nend");
    auto diff = workingDiff(before, buffer.document);
    const auto begin = diff.workingOffset(diff.patchOffset(6)), end = diff.workingOffset(diff.patchOffset(16));
    check(begin == 6 && end == 16 && buffer.replace(*begin, *end, "changed"), "A working selection could not replace Japanese and emoji text");
    check(buffer.document.text == "keep\r\nchanged\r\nend" && buffer.dirty(), "Diff editing altered unrelated text or CRLF endings");
    verify(before, buffer.document);
    size_t anchor = 0, caret = 0;
    check(buffer.undo(anchor, caret) && buffer.document.text == "keep\r\n日本😀\r\nend" && !buffer.dirty(), "Diff edits did not use the ordinary undo history");
    check(buffer.redo(anchor, caret) && buffer.document.text == "keep\r\nchanged\r\nend", "Diff redo lost the working source");
    verify(before, buffer.document);
}
DiffDocument parse(std::string patch) {
    DiffDocument result; result.patch.text = std::move(patch); indexDiff(result); return result;
}
void diffChangeMarks() {
    const auto verify = [](const DiffDocument& diff, bool inlineView, const std::vector<DiffChange>& expected) {
        const auto ranges = changedDiffRows(diff, inlineView);
        check(ranges.size() == expected.size(), "Diff overview missed changes or marked context/metadata");
        for (size_t i = 0; i < ranges.size(); ++i)
            check(ranges[i].begin == expected[i].begin && ranges[i].end == expected[i].end && ranges[i].removed == expected[i].removed,
                "Diff overview lost display order, a change boundary or its addition/deletion color");
    };
    const auto mixed = parse("@@ -1,6 +1,5 @@\n head\n-old1\n-old2\n+new\n middle\n-gone\n+added\n tail\n");
    verify(mixed, false, {{1, 2, false}, {2, 3, true}, {4, 5, false}});
    verify(mixed, true, {{1, 3, true}, {3, 4, false}, {5, 6, true}, {6, 7, false}});
    for (const bool inlineView : {false, true}) {
        verify(parse("@@ -1,3 +1 @@\n-first\n same\n-last\n"), inlineView, {{0, 1, true}, {2, 3, true}});
        verify(parse("@@ -0,0 +1,2 @@\n+\n+日本😀\n"), inlineView, {{0, 2, false}});
        verify(parse("@@ -1 +0,0 @@\n-\n\\ No newline at end of file\n"), inlineView, {{0, 1, true}});
        verify(parse(""), inlineView, {});
        verify(parse("@@ -1 +1 @@\n same\n"), inlineView, {});
    }
    auto all = parse("diff --git a/a.txt b/a.txt\n@@ -1,2 +1,2 @@\n-abcdefghijkl\n+x\n tail\n"
        "diff --git a/b.txt b/b.txt\nnew file mode 100644\n--- /dev/null\n+++ b/b.txt\n@@ -0,0 +1 @@\n+日本😀\n");
    indexDiff(all, true);
    verify(all, false, {{1, 2, false}, {5, 6, false}});
    verify(all, true, {{1, 2, true}, {2, 3, false}, {6, 7, false}});
    DiffLayout layout;
    for (const bool inlineView : {false, true}) for (const int columns : {1, 4, 80}) {
        layout.build(all, inlineView, columns);
        check(layout.rowStart(all.rowCount(inlineView)) == layout.rows(), "Diff overview lost the final wrapped boundary");
        for (const auto& range : changedDiffRows(all, inlineView)) {
            const auto begin = layout.rowStart(range.begin), end = layout.rowStart(range.end);
            check(end > begin && layout.row(begin).row == range.begin && layout.row(end - 1).row == range.end - 1,
                "Diff overview did not cover the changed rows' wrapped continuations");
        }
        check(layout.rowStart(2) - layout.rowStart(1) == wrappedLineRows("abcdefghijkl", columns),
            "Diff overview ignored the longer side of a split replacement or retained its old wrapping");
    }
    orderDiffFiles(all, {"b.txt", "a.txt"});
    verify(all, false, {{2, 3, false}, {4, 5, false}});
    hideDiffFiles(all, {"b.txt"});
    verify(all, false, {{1, 2, false}});
    verify(all, true, {{1, 2, true}, {2, 3, false}});
    hideDiffFiles(all, {"a.txt"});
    verify(all, true, {});
    layout.build(all, true, 4);
    check(layout.rowStart(0) == 0 && layout.rowStart(100) == 0, "An empty diff retained overview boundaries");
    // Editable Changes rebuild from the current buffer; Staged Changes remain
    // based on their own patch snapshot. Undo and base refresh remove old marks.
    EditBuffer buffer; buffer.document = sourceDocument("head\ntail"); buffer.initialize(buffer.document.text);
    const auto before = buffer.document;
    check(buffer.replace(5, 5, "new\n"), "Cannot edit the diff overview fixture");
    const auto staged = workingDiff(before, buffer.document);
    for (const bool inlineView : {false, true}) {
        verify(staged, inlineView, {{1, 2, false}});
        size_t anchor = 0, caret = 0;
        check(buffer.undo(anchor, caret), "Cannot undo the diff overview fixture");
        verify(workingDiff(before, buffer.document), inlineView, {});
        verify(staged, inlineView, {{1, 2, false}});
        check(buffer.redo(anchor, caret), "Cannot redo the diff overview fixture");
        verify(workingDiff(before, buffer.document), inlineView, {{1, 2, false}});
        verify(workingDiff(buffer.document, buffer.document), inlineView, {});
    }
}
Style styleAt(const DiffDocument& diff, DiffLine source, size_t byte) {
    auto state = source.state;
    std::vector<Token> tokens;
    lexLine(diff.line(source), source.language, state, &tokens);
    for (const auto& token : tokens) if (token.begin <= byte && byte < token.end) return token.style;
    return Style::Text;
}
void syntaxHighlighting() {
    const auto diff = parse(
        "diff --git a/file.CPP b/file.CPP\n--- a/file.CPP\n+++ b/file.CPP\n@@ -1,3 +1,4 @@\n"
        " int unchanged = 1;\n-const char* value = \"before\"; // 古い\n"
        "+const char* value = \"after\"; // 新しい\n+return 2;\n // tail\n");
    for (const bool inlineView : {false, true}) for (size_t i = 0; i < diff.rowCount(inlineView); ++i) {
        const auto row = diff.displayRow(i, inlineView);
        for (const auto source : {row.before, row.after}) {
            if (!source.number) continue;
            const auto text = diff.line(source);
            check(source.language == Language::CLike, "Every diff layout and side must retain its file's language");
            if (text.substr(0, 2) == "//") check(styleAt(diff, source, 0) == Style::Comment, "Context comments lost their syntax style");
            else check(styleAt(diff, source, 0) == Style::Keyword, "Diff prefixes must not shift keyword token offsets");
            const auto quote = text.find('"'), comment = text.find("//"), digit = text.find_first_of("12");
            if (quote != text.npos) check(styleAt(diff, source, quote + 1) == Style::String, "Changed strings lost their syntax style");
            if (comment != text.npos) check(styleAt(diff, source, comment + 3) == Style::Comment, "UTF-8 comments lost their syntax style");
            if (digit != text.npos) check(styleAt(diff, source, digit) == Style::Number, "Diff numbers lost their syntax style");
        }
    }
    check(diff.selectedText(true, 0, diff.patch.text.size()) == "int unchanged = 1;\nconst char* value = \"after\"; // 新しい\nreturn 2;\n// tail\n",
        "Syntax indexing must not alter copied source text");
}
void multilineSyntax() {
    const auto diff = parse("--- a/file.cpp\n+++ b/file.cpp\n@@ -1,6 +1,6 @@\n"
        " /* shared\n context\n-*/ int old = 1;\n+new comment\n int between = 2;\n-tail\n+*/ int fresh = 3;\n return 4;\n");
    check(styleAt(diff, diff.rows[1].before, 0) == Style::Comment && styleAt(diff, diff.rows[1].after, 0) == Style::Comment,
        "Multiline comments must continue on both sides");
    check(styleAt(diff, diff.rows[2].before, 3) == Style::Keyword && styleAt(diff, diff.rows[2].after, 0) == Style::Comment,
        "A removed comment terminator must affect only the original side");
    check(styleAt(diff, diff.rows[3].before, 0) == Style::Keyword && styleAt(diff, diff.rows[3].after, 0) == Style::Comment,
        "Shared context must retain independent before/after lexer states");
    check(styleAt(diff, diff.rows[4].after, 3) == Style::Keyword && styleAt(diff, diff.rows[5].before, 0) == Style::Keyword &&
        styleAt(diff, diff.rows[5].after, 0) == Style::Keyword, "Added comment terminators must restore subsequent keywords");
    for (const auto& fixture : std::vector<std::pair<std::string, std::string>>{{"py", "\"\"\""}, {"ts", "`"}}) {
        const auto strings = parse("--- a/file." + fixture.first + "\n+++ b/file." + fixture.first + "\n@@ -1,3 +1,3 @@\n-" +
            fixture.second + "old\n+" + fixture.second + "new\n body\n " + fixture.second + "\n");
        check(styleAt(strings, strings.rows[1].before, 0) == Style::String && styleAt(strings, strings.rows[1].after, 0) == Style::String,
            "Python triple strings and C-like template literals must span diff lines");
    }
    const auto hunks = parse("--- a/file.cpp\n+++ b/file.cpp\n@@ -1 +1 @@\n-/* old\n+/* new\n"
        "@@ -20 +20 @@\n-return 1;\n+return 2;\n");
    check(styleAt(hunks, hunks.rows[1].before, 0) == Style::Keyword && styleAt(hunks, hunks.rows[1].after, 0) == Style::Keyword,
        "Lexer state must not leak across omitted source ranges");
}
void surroundingContext() {
    DiffDocument full;
    full.patch.text = "diff --git a/many.cpp b/many.cpp\n--- a/many.cpp\n+++ b/many.cpp\n@@ -1,40 +1,40 @@\n";
    for (int line = 1; line <= 40; ++line) {
        if (line == 10) full.patch.text += "-old comment\n+new comment\n";
        else if (line == 16) full.patch.text += "-*/ int old = 1;\n+still a comment\n";
        else if (line == 30) full.patch.text += "-int old = 30;\n+*/ int fresh = 30;\n";
        else full.patch.text += " " + (line == 1 ? std::string("/* hidden opener") :
            line == 40 ? std::string(400, 'x') : "int context = " + std::to_string(line) + ";") + "\n";
    }
    indexDiff(full, true);
    auto diff = full;
    limitDiffContext(diff);
    check(full.rows.size() == 41 && diff.rows.size() == 21 && diff.rowCount(true) == 24,
        "Default context must merge nearby changes and omit distant unchanged lines");
    check(diff.patch.text == full.patch.text && diff.maxColumns < full.maxColumns,
        "Context filtering changed source offsets or kept the width of an omitted line");
    const auto visible = [](DiffRow row) {
        const auto number = row.before.number ? row.before.number : row.after.number;
        return row.heading || (number >= 7 && number <= 19) || (number >= 27 && number <= 33);
    };
    for (const bool inlineView : {false, true}) {
        size_t next = 0;
        std::string copied;
        for (size_t i = 0; i < full.rowCount(inlineView); ++i) {
            const auto expected = full.displayRow(i, inlineView);
            if (!visible(expected)) continue;
            check(next < diff.rowCount(inlineView), "Context filtering lost a visible source row");
            const auto row = diff.displayRow(next, inlineView);
            check(row.before.number == expected.before.number && row.after.number == expected.after.number &&
                row.before.row == expected.before.row && row.after.row == expected.after.row && row.heading == expected.heading,
                "Context filtering changed line numbers, source offsets or Inline replacement order");
            const auto file = diff.fileForRow(next, inlineView);
            check(file && file->path == "many.cpp", "Context filtering lost the sticky filename");
            for (const bool after : {false, true}) {
                const auto source = after ? row.after : row.before;
                if (!source.number) continue;
                check(diff.rowForLine(source, after, inlineView) == next,
                    "Filtered source positions failed to round-trip");
                check(diff.inlineRowForText(diff.offset(source), diff.offset(source) + diff.line(source).size()).has_value(),
                    "Search cannot find visible context or changes");
            }
            const auto source = inlineView && !row.after.number ? row.before : row.after;
            if (source.number) copied += std::string(diff.line(source)) + "\n";
            ++next;
        }
        check(next == diff.rowCount(inlineView) && diff.selectedText(true, 0, diff.patch.text.size(), inlineView) == copied,
            "Filtered selection copied omitted lines or lost visible text");
        DiffLayout layout;
        for (const int columns : {4, 80}) {
            layout.build(diff, inlineView, columns);
            for (size_t i = 0; i < layout.rows(); ++i)
                check(visible(diff.displayRow(layout.row(i).row, inlineView)), "Wrapping restored an omitted line");
        }
    }
    const auto hidden = full.rows[1].before;
    check(!diff.inlineRowForText(full.offset(hidden), full.offset(hidden) + full.line(hidden).size()),
        "Search found an omitted source line");
    for (const auto& row : diff.rows) {
        if (row.before.number == 16) check(styleAt(diff, row.before, 3) == Style::Keyword &&
            styleAt(diff, row.after, 0) == Style::Comment, "Omitting a comment opener changed independent lexer states");
        if (row.before.number == 17) check(styleAt(diff, row.before, 0) == Style::Keyword &&
            styleAt(diff, row.after, 0) == Style::Comment, "Context lines lost their independent lexer states");
        if (row.before.number == 30) check(styleAt(diff, row.before, 0) == Style::Keyword &&
            styleAt(diff, row.after, 3) == Style::Keyword, "A gap between visible changes reset lexer states");
    }
    const auto count = diff.rows.size();
    limitDiffContext(diff);
    check(diff.rows.size() == count, "Repeating context filtering removed visible lines");
    auto changesOnly = full;
    limitDiffContext(changesOnly, 0);
    check(changesOnly.rows.size() == 4 && changesOnly.rowCount(true) == 7,
        "Zero context lost changes or retained unchanged rows");
    limitDiffContext(full, 40);
    check(full.rows.size() == 41, "A context window larger than the file lost source rows");

    DiffDocument files;
    files.patch.text = "diff --git a/end.txt b/end.txt\n@@ -1,6 +1,6 @@\n 1\n 2\n 3\n 4\n 5\n-old\n+new\n"
        "diff --git a/start.txt b/start.txt\n@@ -1,6 +1,6 @@\n-old\n+new\n 2\n 3\n 4\n 5\n 6\n"
        "diff --git a/old.txt b/renamed.txt\nsimilarity index 100%\nrename from old.txt\nrename to renamed.txt\n"
        "diff --git a/deleted.txt b/deleted.txt\n--- a/deleted.txt\n+++ /dev/null\n@@ -1,5 +0,0 @@\n-1\n-2\n-3\n-4\n-5\n" +
        untrackedPatch("added.txt", "1\n2\n3\n4\n5\n") + untrackedPatch("empty.txt", "") +
        "diff --git a/binary.png b/binary.png\nBinary files a/binary.png and b/binary.png differ\n";
    indexDiff(files, true);
    orderDiffFiles(files, {"binary.png", "start.txt", "end.txt", "renamed.txt", "deleted.txt", "added.txt", "empty.txt"});
    hideDiffFiles(files, {"empty.txt"});
    limitDiffContext(files);
    check(files.files.size() == 6, "Context filtering lost metadata-only or added/deleted files");
    for (const bool inlineView : {false, true}) {
        size_t start = 0, end = 0, added = 0, deleted = 0;
        for (size_t i = 0; i < files.rowCount(inlineView); ++i) {
            const auto file = files.fileForRow(i, inlineView);
            check(file && files.rows[file->row].heading, "A compacted file boundary no longer points at its heading");
            const auto row = files.displayRow(i, inlineView);
            const auto source = row.after.number ? row.after : row.before;
            if (!source.number) continue;
            if (file->path == "start.txt") { ++start; check(source.number <= 4, "Context leaked into the end of the next file"); }
            if (file->path == "end.txt") { ++end; check(source.number >= 3, "Context leaked into the start of the previous file"); }
            if (file->path == "added.txt") ++added;
            if (file->path == "deleted.txt") ++deleted;
        }
        check(start == (inlineView ? 5u : 4u) && end == start && added == 5 && deleted == 5,
            "File boundaries, additions or deletions were truncated by context filtering");
    }
    DiffDocument empty;
    indexDiff(empty, true); limitDiffContext(empty);
    check(empty.rows.empty() && empty.inlineOrder.empty() && empty.files.empty(), "An empty comparison gained context rows");
}
void syntaxLanguages() {
    const std::vector<std::pair<std::string, Language>> files{
        {"src/日本語.CPP", Language::CLike}, {"src/with spaces.py\t", Language::Python},
        {"script.sh", Language::Shell}, {"data.json", Language::Json}, {"config.yaml", Language::Config},
        {"dir/CMakeLists.txt", Language::Config}, {"unknown.xyz", Language::Plain}, {"no-extension", Language::Plain}, {".py", Language::Plain},
        {"\"dir/quoted\\\"name.py\"", Language::Python}, {"\"dir/escaped\\tname.cpp\"", Language::CLike},
        {"\"dir/\\346\\227\\245\\346\\234\\254.py\"", Language::Python}};
    for (const auto& file : files) {
        const auto diff = parse("--- " + file.first + "\n+++ " + file.first + "\n@@ -1 +1 @@\n-return \"日本語\" + 41\n+return \"日本語\" + 42\n");
        const auto row = diff.rows[0];
        for (const auto source : {row.before, row.after}) {
            check(source.language == file.second, "Diff language detection lost a supported suffix or a quoted filename");
            const auto text = diff.line(source);
            const bool plain = file.second == Language::Plain;
            check(styleAt(diff, source, 0) == (plain ? Style::Text : Style::Keyword) &&
                styleAt(diff, source, 8) == (plain ? Style::Text : Style::String) &&
                styleAt(diff, source, text.size() - 1) == (plain ? Style::Text : Style::Number),
                "Diff languages must use the same token styles as normal documents");
        }
    }
    const auto added = parse(untrackedPatch("new.py", "return 42\n"));
    check(added.rows[0].after.language == Language::Python && styleAt(added, added.rows[0].after, 0) == Style::Keyword,
        "Untracked files in All Changes must use their source language");
    const auto deleted = parse("--- a/deleted.py\n+++ /dev/null\n@@ -1 +0,0 @@\n-return 42\n");
    check(deleted.rows[0].before.language == Language::Python && styleAt(deleted, deleted.rows[0].before, 0) == Style::Keyword,
        "Deleted files must use the original path rather than /dev/null");
    auto combined = parse("diff --git a/one.cpp b/one.cpp\n--- a/one.cpp\n+++ b/one.cpp\n@@ -1 +1 @@\n-/* old\n+/* new\n" +
        untrackedPatch("two.py", "return 42\n") + "diff --git a/plain b/plain\n@@ -1 +1 @@\n-before\n+after\n");
    for (const bool headings : {false, true}) {
        indexDiff(combined, headings);
        for (const auto& row : combined.rows) {
            if (combined.line(row.after) == "return 42") check(row.after.language == Language::Python && styleAt(combined, row.after, 0) == Style::Keyword,
                "All Changes must reset the language and multiline state for each file");
            if (combined.line(row.after) == "after") check(row.after.language == Language::Plain && row.after.state == LexState::Normal,
                "A file without source headers must not inherit the preceding file's language");
        }
    }
    combined.patch.text = "@@ -1 +1 @@\n-return 1\n+return 2\n"; indexDiff(combined);
    check(styleAt(combined, combined.rows[0].after, 0) == Style::Text, "Reindexing retained a previous file's syntax metadata");
}
void fileHeadings() {
    const std::vector<std::pair<std::string, std::string>> fixtures{
        {"diff --git a/src/one b/two.txt b/src/one b/two.txt\nold mode 100644\nnew mode 100755\n", "src/one b/two.txt"},
        {untrackedPatch("新しい file.cpp", "return 42;\n"), "新しい file.cpp"},
        {"diff --git a/deleted.py b/deleted.py\ndeleted file mode 100644\n--- a/deleted.py\n+++ /dev/null\n@@ -1 +0,0 @@\n-old\n", "deleted.py"},
        {"diff --git a/old name.txt b/new name.txt\nsimilarity index 100%\nrename from old name.txt\nrename to new name.txt\n", "new name.txt"},
        {"diff --git \"a/old\\tname\" \"b/new\\\"name\"\n--- \"a/old\\tname\"\n+++ \"b/new\\\"name\"\n@@ -1 +1 @@\n-old\n+new\n", "new\"name"},
        {"diff --git \"a/\\346\\227\\245\\346\\234\\254.txt\" \"b/\\346\\227\\245\\346\\234\\254.txt\"\nBinary files differ\n", "日本.txt"},
        {"diff --git a/src/with spaces.py b/src/with spaces.py\n--- a/src/with spaces.py\t\n+++ b/src/with spaces.py\t\n@@ -1 +1 @@\n-old\n+new\n", "src/with spaces.py"},
        {untrackedPatch("empty b/file", ""), "empty b/file"},
        {untrackedPatch("image 日本語.png", std::string_view("\0", 1)), "image 日本語.png"},
        {"diff --git \"a/back\\\\slash.txt\" \"b/back\\\\slash.txt\"\nold mode 100644\nnew mode 100755\n", "back\\slash.txt"}
    };
    for (const auto& fixture : fixtures) {
        DiffDocument single; single.patch.text = fixture.first;
        indexDiff(single, true);
        check(single.files.size() == 1 && single.files[0].path == fixture.second,
            "All Changes must retain its filename even with only one changed file");
        const auto splitRows = single.rowCount(false), inlineRows = single.rowCount(true);
        const auto before = single.selectedText(false, 0, single.patch.text.size());
        const auto after = single.selectedText(true, 0, single.patch.text.size());
        indexDiff(single, false, true);
        check(single.files.empty() && !single.fileForRow(0, false) && !single.fileForRow(0, true),
            "A read-only single-file diff retained a sticky filename");
        check(single.rowCount(false) + 1 == splitRows && single.rowCount(true) + 1 == inlineRows,
            "Hiding a single-file heading removed source rows or binary/empty/mode/rename details");
        check(single.selectedText(false, 0, single.patch.text.size()) == before &&
            single.selectedText(true, 0, single.patch.text.size()) == after && single.patch.text == fixture.first,
            "Hiding a filename changed the patch or copied source text");
    }
    DiffDocument diff;
    for (const auto& fixture : fixtures) diff.patch.text += fixture.first;
    const auto original = diff.patch.text;
    indexDiff(diff, true);
    check(diff.files.size() == fixtures.size(), "Every changed file needs one filename, including binary, empty and mode-only files");
    for (size_t i = 0; i < fixtures.size(); ++i)
        check(diff.files[i].path == fixtures[i].second, "File headings must use one decoded path, preferring the destination except for deletions");
    for (bool inlineView : {false, true}) {
        DiffLayout layout; layout.build(diff, inlineView, 2);
        size_t file = 0;
        for (size_t visual = 0; visual < layout.rows(); ++visual) {
            const size_t row = layout.row(visual).row;
            const auto change = diff.displayRow(row, inlineView);
            if (file + 1 < diff.files.size() && change.heading == diff.rows[diff.files[file + 1].row].heading) ++file;
            check(diff.fileForRow(row, inlineView) == &diff.files[file], "Sticky filenames must follow file boundaries across metadata and wrapped source rows in both layouts");
        }
        check(diff.fileForRow(diff.rowCount(inlineView), inlineView) == nullptr, "A row past the diff must not retain a sticky filename");
    }
    check(diff.patch.text == original, "Filename display must not rewrite the patch snapshot");
    std::vector<std::string> order;
    std::string reordered;
    for (auto file = fixtures.rbegin(); file != fixtures.rend(); ++file) {
        order.push_back(file->second); reordered += file->first;
    }
    orderDiffFiles(diff, order);
    check(diff.patch.text == reordered && diff.files.size() == fixtures.size(),
        "Ordering files must move whole patches without losing empty, binary, deleted or renamed files");
    for (size_t i = 0; i < order.size(); ++i) check(diff.files[i].path == order[i], "Ordered file headings lost their decoded paths");
    for (const bool inlineView : {false, true}) {
        size_t file = 0;
        for (size_t row = 0; row < diff.rowCount(inlineView); ++row) {
            const auto change = diff.displayRow(row, inlineView);
            if (file + 1 < diff.files.size() && change.heading == diff.rows[diff.files[file + 1].row].heading) ++file;
            check(diff.fileForRow(row, inlineView) == &diff.files[file], "Ordering files broke sticky headings in Inline or Split");
            for (const auto source : {change.before, change.after}) if (source.number && !diff.line(source).empty()) {
                const size_t begin = diff.offset(source), end = begin + diff.line(source).size();
                const auto inlineRow = diff.inlineRowForText(begin, end);
                check(inlineRow && diff.fileForRow(*inlineRow, true)->path == order[file], "Ordering files broke text search row mapping");
                check(diff.selectedText(source.row == change.after.row, begin, end, inlineView) == diff.line(source),
                    "Ordering files broke copying source text");
            }
        }
    }
    orderDiffFiles(diff, order);
    check(diff.patch.text == reordered, "Applying the same file order changed the patch");
    orderDiffFiles(diff, {fixtures[0].second, fixtures[0].second, "missing.txt"});
    std::string partial = fixtures[0].first;
    for (size_t i = fixtures.size(); --i > 0;) partial += fixtures[i].first;
    check(diff.patch.text == partial, "Missing or duplicate order paths lost unmatched files or changed their relative order");
    orderDiffFiles(diff, {});
    check(diff.patch.text == partial, "An empty file order changed the patch");
    hideDiffFiles(diff, {"missing.txt"});
    check(diff.patch.text == partial, "Hiding an absent file changed the patch");
    // Remove alternating files to cover leading, interior and trailing blocks,
    // including metadata-only, renamed, deleted, binary and quoted paths.
    std::vector<std::string> hidden;
    std::string visible;
    for (size_t i = 0; i < fixtures.size(); ++i) {
        if (i % 2 == 0) hidden.push_back(fixtures[i].second);
    }
    for (size_t i = fixtures.size(); i-- > 0;) if (i % 2) visible += fixtures[i].first;
    hideDiffFiles(diff, hidden);
    check(diff.patch.text == visible && diff.files.size() == fixtures.size() / 2,
        "Hiding files left part of a patch or removed a visible file");
    for (bool inlineView : {false, true}) {
        DiffLayout layout; layout.build(diff, inlineView, 3);
        for (size_t row = 0; row < diff.rowCount(inlineView); ++row) {
            const auto file = diff.fileForRow(row, inlineView);
            check(file && std::find(hidden.begin(), hidden.end(), file->path) == hidden.end(), "A hidden file retained a sticky heading");
            const auto change = diff.displayRow(row, inlineView);
            for (const auto source : {change.before, change.after}) if (source.number && !diff.line(source).empty()) {
                const auto begin = diff.offset(source), end = begin + diff.line(source).size();
                check(diff.inlineRowForText(begin, end).has_value(), "Filtering broke search row mapping");
                check(diff.selectedText(source.row == change.after.row, begin, end, inlineView) == diff.line(source), "Filtering broke copying visible text");
            }
        }
        check(layout.rows() >= diff.rowCount(inlineView), "Filtering lost wrapped rows");
    }
    std::vector<std::string> remaining;
    for (const auto& file : diff.files) remaining.push_back(file.path);
    hideDiffFiles(diff, remaining);
    check(diff.patch.text.empty() && diff.rows.empty() && diff.files.empty() && diff.inlineOrder.empty(), "Hiding every file retained stale display/search rows");
    diff.patch.text = fixtures.front().first; indexDiff(diff, true);
    hideDiffFiles(diff, {fixtures.front().second});
    check(diff.patch.text.empty() && diff.files.empty(), "A single-file All Changes could not be hidden");
    diff.patch.text = original; indexDiff(diff, true);
    check(diff.files.size() == fixtures.size() && diff.patch.text == original, "Reloading visible files did not restore complete patches");
    indexDiff(diff);
    check(diff.files.empty() && !diff.fileForRow(0, true), "Reindexing without headings must clear sticky filenames");
    diff.patch.text.clear(); indexDiff(diff, true);
    check(diff.files.empty() && !diff.fileForRow(0, false), "An empty diff must clear sticky filenames");
}
void alignment() {
    const auto diff = parse(
        "diff --git a/file.cpp b/file.cpp\nindex 1234567..7654321 100644\n"
        "--- a/file.cpp\n+++ b/file.cpp\n@@ -10,5 +20,6 @@ function\n"
        " context\n-old one\n-old two\n+new one\n unchanged\n+extra one\n+extra two\n last\n"
        "@@ -40 +70 @@\n-before\n+after\n");
    check(diff.rows.size() == 8, "Metadata must not produce display rows");
    const auto& context = diff.rows[0];
    check(!context.changed && context.before.number == 10 && context.after.number == 20 &&
        diff.line(context.before) == "context" && diff.line(context.after) == "context", "Context must use each file's line numbers");
    const auto& replacement = diff.rows[1];
    check(replacement.changed && replacement.before.number == 11 && replacement.after.number == 21 &&
        diff.line(replacement.before) == "old one" && diff.line(replacement.after) == "new one", "Replacement lines must align");
    check(diff.rows[2].changed && diff.rows[2].before.number == 12 && !diff.rows[2].after.number,
        "Unpaired removals need an empty cell on the right");
    check(diff.rows[3].before.number == 13 && diff.rows[3].after.number == 22 && !diff.rows[3].changed,
        "Context after uneven replacements must stay aligned");
    check(!diff.rows[4].before.number && diff.rows[4].after.number == 23 && diff.rows[5].after.number == 24,
        "Unpaired additions need empty cells on the left");
    check(diff.rows[6].before.number == 14 && diff.rows[6].after.number == 25,
        "Insertions must advance only the new file's line numbers");
    check(diff.rows[7].before.number == 40 && diff.rows[7].after.number == 70,
        "Each hunk must restore source line numbers, including omitted counts");
    check(diff.maxColumns == 9, "Scrollbar width must exclude prefixes and metadata");
    check(diff.selectedText(false, 0, diff.patch.text.size()) == "context\nold one\nold two\nunchanged\nlast\nbefore\n",
        "Copying the original side must omit metadata, prefixes and additions");
    check(diff.selectedText(true, 0, diff.patch.text.size()) == "context\nnew one\nunchanged\nextra one\nextra two\nlast\nafter\n",
        "Copying the new side must omit metadata, prefixes and removals");
    const size_t start = diff.offset(replacement.after);
    check(diff.selectedText(true, start + 1, start + 5) == "ew o" && diff.selectedText(true, start + 5, start + 1) == "ew o",
        "Partial and backward selections must copy the selected bytes");
}
void additionsAndDeletions() {
    const auto added = parse("new file mode 100644\n--- /dev/null\n+++ b/new\n@@ -0,0 +1,3 @@\n+\n+--- literal\n+日本語\n");
    check(added.rows.size() == 3 && !added.rows[0].before.number && added.rows[0].after.number == 1 && added.line(added.rows[0].after).empty(),
        "A new file may begin with an empty line");
    check(added.line(added.rows[1].after) == "--- literal" && added.maxColumns == 11,
        "Source text resembling metadata must remain visible");
    check(added.selectedText(true, 0, added.patch.text.size()) == "\n--- literal\n日本語\n", "Copy must preserve blank lines and UTF-8");
    const auto removed = parse("deleted file mode 100644\n@@ -1,2 +0,0 @@\n-+++ literal\n-@@ source\n\\ No newline at end of file\n");
    check(removed.rows.size() == 2 && !removed.rows[1].after.number && removed.rows[1].before.number == 2,
        "Deleted files must leave the right side empty");
    check(removed.selectedText(false, 0, removed.patch.text.size()) == "+++ literal\n@@ source",
        "Copy must preserve a missing final newline and source text resembling metadata");
    check(removed.selectedText(true, 0, removed.patch.text.size()).empty(), "An empty side must copy no text");
    check(added.rowCount(true) == 3 && removed.rowCount(true) == 2,
        "Inline additions and deletions must omit empty alignment cells");
}
void inlineLayout() {
    const auto diff = parse("@@ -10,4 +20,5 @@\n context\n-old1\n-old2\n+new1\n+new2\n+new3\n tail\n");
    check(diff.rowCount(false) == 5 && diff.rowCount(true) == 7, "Inline replacements must display both removed and added lines");
    const std::vector<std::string> expected{"context", "old1", "old2", "new1", "new2", "new3", "tail"};
    for (size_t i = 0; i < diff.rowCount(true); ++i) {
        const auto row = diff.displayRow(i, true);
        const auto source = row.after.number ? row.after : row.before;
        check(diff.line(source) == expected[i], "Inline changes must list all removals before all additions");
        if (i == 0 || i == 6) check(!row.changed && row.before.number && row.after.number, "Inline context must retain both line numbers and appear once");
        else if (i < 3) check(row.changed && row.before.number == 10 + i && !row.after.number, "Inline removals must show only the original line number");
        else check(row.changed && !row.before.number && row.after.number == 18 + i, "Inline additions must show only the new line number");
        for (const bool after : {false, true}) {
            const auto line = after ? row.after : row.before;
            if (!line.number) continue;
            check(diff.rowForLine(line, after, true) == i, "Switching to inline must find the same source line");
            const auto split = diff.displayRow(diff.rowForLine(line, after, false), false);
            check((after ? split.after : split.before).row == line.row, "Switching to split must find the same source line");
        }
    }
    check(diff.selectedText(false, 0, diff.patch.text.size(), true) == "context\nold1\nold2\nnew1\nnew2\nnew3\ntail\n",
        "Inline copy must include both kinds of changes and omit metadata and prefixes");
    const auto oldLine = diff.displayRow(1, true).before, newLine = diff.displayRow(4, true).after;
    check(diff.selectedText(true, diff.offset(oldLine) + 1, diff.offset(newLine) + 3, true) == "ld1\nold2\nnew1\nnew",
        "An inline selection may span removed and added text");
    check(diff.selectedText(false, diff.offset(newLine) + 3, diff.offset(oldLine) + 1, true) == "ld1\nold2\nnew1\nnew",
        "Backward inline selections must copy the same mixed text");
    const auto hunks = parse("@@ -1 +1 @@\n-old1\n+new1\n@@ -10 +10 @@\n-old2\n+new2\n");
    check(hunks.selectedText(false, 0, hunks.patch.text.size(), true) == "old1\nnew1\nold2\nnew2\n",
        "Inline ordering must preserve separate hunks without context rows");
}
void edgeCases() {
    const auto crlf = parse("@@ -2 +2 @@\r\n-\tあ\r\n+\tい\r\n\\ No newline at end of file\r\n");
    check(crlf.rows.size() == 1 && crlf.line(crlf.rows[0].before) == "\tあ" && crlf.maxColumns == 6,
        "CRLF, tabs and wide characters must use source display widths");
    check(crlf.selectedText(true, 0, crlf.patch.text.size()) == "\tい", "No-newline markers must not be copied");
    check(crlf.selectedText(false, 0, crlf.patch.text.size()) == "\tあ\n", "Each side must retain its own final newline");
    const auto noNewlines = parse("@@ -1 +1 @@\n-old\n\\ No newline at end of file\n+new\n\\ No newline at end of file\n");
    check(noNewlines.rows.size() == 1 && noNewlines.selectedText(false, 0, noNewlines.patch.text.size()) == "old" &&
        noNewlines.selectedText(true, 0, noNewlines.patch.text.size()) == "new", "Newline markers must not split a replacement group");
    check(noNewlines.selectedText(false, 0, noNewlines.patch.text.size(), true) == "old\nnew",
        "Inline copy must separate displayed lines even when both sources lack a final newline");
    for (const auto* patch : {"", "diff --git a/a b/b\nold mode 100644\nnew mode 100755\n",
        "diff --git a/a b/b\nBinary files a/a and b/b differ\n", "@@@ -1,1 -1,1 +1,1 @@@\n--old\n++new\n",
        "@@ -4294967296 +1 @@\n-old\n+new\n", "@@ -0 +1 @@\n-old\n+new\n"})
        check(parse(patch).rows.empty(), "Metadata-only, binary and unsupported or invalid hunks must not become source text");
    auto reused = parse("@@ -1 +1 @@\n-a\n+b\n");
    reused.patch.text.clear(); indexDiff(reused);
    check(reused.rows.empty() && reused.inlineOrder.empty() && reused.maxColumns == 0, "Reindexing must discard old rows and widths");
}
void viewPositions() {
    const auto diff = parse("@@ -10,4 +20,5 @@\n context\n-old1\n-old2\n+new1\n+new2\n+new3\n tail\n");
    for (const bool after : {false, true}) {
        for (size_t row = 0; row < diff.rowCount(true); ++row)
            check(diff.mapRow(row, true, true, after) == row, "Saved inline positions must retain the exact row independently of the selection side");
        for (size_t row = 0; row < diff.rowCount(false); ++row)
            check(diff.mapRow(diff.mapRow(row, false, true, after), true, false, after) == row,
                "Saving split positions in inline coordinates must preserve their source rows");
    }
    check(diff.mapRow(6, true, false, false) == 4 && diff.mapRow(4, false, true, false) == 6,
        "A tab's context position must survive changing the project layout in another tab");
    check(diff.mapRow(1, false, true, false) == 1 && diff.mapRow(1, false, true, true) == 3,
        "Restoring a replacement must retain the selected side");
    check(diff.mapRow(5, true, false, false) == 3 && diff.mapRow(3, false, true, false) == 5,
        "Positions on unpaired additions must fall back to the available side");
    const auto deleted = parse("@@ -1,2 +0,0 @@\n-first\n-second\n");
    check(deleted.mapRow(1, false, true, true) == 1, "Positions in deleted files must fall back to the original side");
    check(diff.mapRow(100, false, true, false) == 6 && diff.mapRow(100, true, false, true) == 4 &&
          diff.mapRow(100, false, false, true) == 4 && parse("").mapRow(100, false, true, false) == 0,
        "Restoring positions after a diff shrinks must stay within the document");
}
void wrapping() {
    const auto diff = parse("@@ -1,3 +1,3 @@\n abcdefghij\n-abcdefghijkl\n+x\n tail\n");
    const auto original = diff.patch.text;
    DiffLayout layout; layout.build(diff, false, 4);
    check(layout.rows() == 7, "Split diff height must use the taller replacement side");
    check(layout.row(4).row == 1 && layout.row(4).continuation == 1 && layout.row(6).row == 2,
        "Wrapped replacements must keep the following context aligned");
    const auto before = layout.textRow(diff, 4, false), padding = layout.textRow(diff, 4, true);
    check(before.begin == 4 && before.end == 8 && before.column == 4,
        "Diff continuations must use source bytes without patch prefixes");
    check(padding.begin == 1 && padding.end == 1, "A shorter split side must have empty padding without repeating its text");
    check(layout.rowForOffset(diff, 1, 8, false) == 5 && layout.rowForOffset(diff, 1, 1, true) == 3,
        "Split search and scroll positions must use each side's own wrap boundaries");
    layout.build(diff, true, 4);
    check(layout.rows() == 8 && layout.row(6).row == 2 && layout.textRow(diff, 6, true).end == 1,
        "Inline diff must wrap removals and additions independently");
    check(layout.rowForOffset(diff, 1, 4, false) == 4 && layout.rowForOffset(diff, 2, 0, true) == 6,
        "Inline positions must preserve the source side and continuation");
    check(diff.patch.text == original && diff.selectedText(false, diff.offset(diff.rows[1].before) + 2,
        diff.offset(diff.rows[1].before) + 10) == "cdefghij", "Wrapping must not insert newlines into copied source text");

    const auto unicode = parse(u8"@@ -1 +1 @@\r\n-a\t日本😀z\r\n+abc\tい\r\n");
    layout.build(unicode, false, 4);
    check(layout.rows() == 3, "Tabs and Unicode must use source display widths");
    const auto text = layout.textRow(unicode, 1, false);
    check(text.begin == 2 && text.end == 8 && text.column == 4, "Wrapping split UTF-8 or changed tab stops");
    const auto last = layout.textRow(unicode, 2, false);
    check(last.begin == 8 && last.end == 13 && last.column == 8, "Emoji continuation byte boundaries are wrong");
    for (int columns : {1, 2, 3, 4, 7, 80}) for (bool inlineView : {false, true}) {
        layout.build(unicode, inlineView, columns);
        for (size_t i = 0; i < layout.rows(); ++i) {
            const auto row = layout.row(i); const auto change = unicode.displayRow(row.row, inlineView);
            for (bool after : {false, true}) {
                const auto source = after ? change.after : change.before;
                const auto segment = layout.textRow(unicode, i, after);
                if (!source.number || segment.begin == segment.end) continue;
                check(layout.rowForOffset(unicode, row.row, segment.begin, after) == i, "Unicode diff positions failed to round-trip");
                check((static_cast<unsigned char>(unicode.line(source)[segment.begin]) & 0xc0) != 0x80, "Diff row starts inside a UTF-8 character");
            }
        }
    }
    const auto added = parse("@@ -0,0 +1,2 @@\n+abcdefgh\n+\n");
    layout.build(added, false, 3);
    check(layout.rows() == 4 && layout.textRow(added, 1, false).end == 0 && layout.row(3).row == 1,
        "Unpaired additions or empty source lines lost their alignment");
    auto headings = parse("diff --git a/long-file b/long-file\n@@ -1 +1 @@\n-abcdefgh\n+x\n");
    indexDiff(headings, true); layout.build(headings, false, 4);
    check(layout.rows() == 3 && headings.displayRow(layout.row(0).row, false).heading && layout.row(1).row == 1,
        "File headings must remain separate from wrapped source rows");
    layout.build(parse(""), true, 4); check(layout.rows() == 0, "An empty diff retained wrapped rows");
    const auto longLine = parse("@@ -1 +1 @@\n-" + std::string(maxLineColumns + 100, 'x') + "\n+x\n");
    layout.build(longLine, false, 1);
    check(layout.rows() == maxLineColumns && layout.textRow(longLine, maxLineColumns - 1, false).end == maxLineColumns,
        "Diff wrapping must retain the source display length limit");
}
}
void titleHeadings() {
    DiffDocument diff;
    diff.patch.text =
        "diff --git a/src/app/a.cpp b/src/app/a.cpp\n--- a/src/app/a.cpp\n+++ b/src/app/a.cpp\n@@ -1,2 +1,2 @@\n-old\n+new\n same\n"
        "diff --git a/src/b.cpp b/src/b.cpp\nnew file mode 100644\n--- /dev/null\n+++ b/src/b.cpp\n@@ -0,0 +1 @@\n+added\n"
        "diff --git a/root.txt b/root.txt\n--- a/root.txt\n+++ b/root.txt\n@@ -1 +1 @@\n-x\n+y\n";
    indexDiff(diff, true);
    const auto flat = diff;
    titleDiffFiles(diff);
    titleDiffFiles(diff);
    check(diff.titles && diff.rows.size() == flat.rows.size() + 3 && diff.rowCount(true) == flat.rowCount(true) + 3,
        "Title headings must add one row to every file in both layouts");
    const std::vector<size_t> rows{2, 2, 2};
    for (size_t i = 0; i < rows.size(); ++i) for (size_t k = 0; k < rows[i]; ++k)
        check(diff.rows[diff.files[i].row + k].heading == flat.rows[flat.files[i].row].heading && diff.fileForRow(diff.files[i].row + k, false) == &diff.files[i],
            "A title heading row does not belong to its file");
    for (const bool inlineView : {false, true}) {
        std::string expected, actual;
        for (size_t i = 0; i < flat.rowCount(inlineView); ++i) {
            const auto row = flat.displayRow(i, inlineView);
            const auto copies = flat.fileForRow(i, inlineView) && flat.rows[flat.fileForRow(i, inlineView)->row].heading == row.heading && row.heading ?
                static_cast<long>(DiffDocument::titleRows) : 1;
            for (long k = 0; k < copies; ++k) expected += std::to_string(row.heading) + ":" + std::to_string(row.before.number) + ":" + std::to_string(row.after.number) + ",";
        }
        for (size_t i = 0; i < diff.rowCount(inlineView); ++i) {
            const auto row = diff.displayRow(i, inlineView);
            actual += std::to_string(row.heading) + ":" + std::to_string(row.before.number) + ":" + std::to_string(row.after.number) + ",";
            check(diff.mapRow(diff.mapRow(i, inlineView, !inlineView, true), !inlineView, inlineView, true) == i || !row.heading,
                "Split / Inline mapping moved between rows of a title heading");
        }
        check(expected == actual, "Title headings changed source rows or their order");
    }
    auto limited = diff;
    limitDiffContext(limited, 0);
    for (size_t i = 0; i < rows.size(); ++i) for (size_t k = 0; k < rows[i]; ++k)
        check(limited.rows[limited.files[i].row + k].heading == flat.rows[flat.files[i].row].heading, "Context filtering dropped a title heading row");
}
void diffOptions() {
    DiffDocument full;
    full.patch.text =
        "diff --git a/a.cpp b/a.cpp\n--- a/a.cpp\n+++ b/a.cpp\n@@ -1,4 +1,4 @@\n same\n-old\n+new\n+extra\n tail\n-gone\n"
        "diff --git a/b.cpp b/b.cpp\n--- a/b.cpp\n+++ b/b.cpp\n@@ -1,2 +1,2 @@\n-x\n+y\n z\n";
    indexDiff(full, true);
    titleDiffFiles(full);
    const auto lines = [](const DiffDocument& diff, bool inlineView) {
        std::string text;
        for (size_t i = 0; i < diff.rowCount(inlineView); ++i) {
            const auto row = diff.displayRow(i, inlineView);
            text += row.heading ? "#" : std::string(diff.line(row.before)) + "|" + std::string(diff.line(row.after));
            text += ",";
        }
        return text;
    };
    auto before = full;
    filterDiffSide(before, DiffSide::Before);
    check(lines(before, true) == "#,#,same|same,old|,tail|tail,gone|,#,#,x|,z|z,",
        "Before only must keep removed lines, context and headings, and nothing added");
    check(lines(before, false) == lines(before, true) && before.files.size() == 2 && before.patch.text == full.patch.text,
        "Before only must give the same rows in both layouts and keep files and offsets");
    auto after = full;
    filterDiffSide(after, DiffSide::After);
    check(lines(after, true) == "#,#,same|same,|new,|extra,tail|tail,#,#,|y,z|z,",
        "After only must keep added lines, context and headings, and nothing removed");
    check(changedDiffRows(after, true).size() == 2 && !changedDiffRows(after, true)[0].removed, "After only still marks removals");
    auto both = full;
    filterDiffSide(both, DiffSide::Both);
    check(lines(both, true) == lines(full, true), "Both sides changed the diff");

    auto second = full;
    selectDiffFile(second, 1);
    check(second.files.size() == 1 && second.files[0].path == "b.cpp" && second.files[0].row == 0 && lines(second, true) == "#,#,x|,|y,z|z,",
        "One file must keep only its own heading and rows");
    auto first = full;
    selectDiffFile(first, 0);
    check(first.files.size() == 1 && first.files[0].path == "a.cpp" && lines(first, false) == "#,#,same|same,old|new,|extra,tail|tail,gone|,",
        "The first file must end before the next file's heading");
    auto none = full;
    selectDiffFile(none, 2);
    check(lines(none, true) == lines(full, true), "A missing file changed the diff");

    for (size_t i = 0; i < full.rowCount(true); ++i) {
        const auto patchRow = inlinePatchRow(full, i);
        check(inlinePatchRow(full, inlineRowAtPatch(full, patchRow)) == patchRow, "A patch line did not find its Inline row");
    }
    // Patch line 6 is "+new", hidden before the change; the next shown line is " tail" on line 8.
    check(full.patch.line(6) == "+new" && inlinePatchRow(before, inlineRowAtPatch(before, 6)) == 8, "A hidden line must find the next shown line");
    check(inlineRowAtPatch(full, full.patch.lines.size()) == full.rowCount(true), "Past the end must give the row count");
}
int main() {
    try { diffOptions(); revisionHighlights(); editorLineChanges(); editorChangeMarks(); expandedChangeMarks(); changeMarkCenterVisibility(); diffChangeMarks(); editableComparisons(); syntaxHighlighting(); multilineSyntax(); surroundingContext(); syntaxLanguages(); fileHeadings(); titleHeadings(); alignment(); additionsAndDeletions(); inlineLayout(); edgeCases(); viewPositions(); wrapping(); std::cout << "Diff tests passed.\n"; return EXIT_SUCCESS; }
    catch (const std::exception& error) { std::cerr << error.what() << '\n'; return EXIT_FAILURE; }
}
