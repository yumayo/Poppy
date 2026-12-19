#pragma once
#include <algorithm>
#include <chrono>
#include "scrollbars.h"
#include "diff.h"
#include "diff_layout.h"
#include "session.h"
#include "edit_buffer.h"
#include "column_selection.h"
#include "find_bar.h"
#include "text_search.h"
#include "text_layout.h"
#include "editor_scroll.h"
#include "html_preview.h"
#include "csv_view.h"
#include "csv_diff_view.h"
#include "file_tail.h"
#include <memory>

namespace poppy {
class FileDropTarget;
// How a Git diff or comparison is shown. One file at a time applies to diffs
// of several files (All Changes). Without the full file, unchanged lines are
// limited to the context around changes. Single-file diffs, which can be
// edited, and diffs of several files keep their own full-file choice.
// A one-sided view is always shown Inline.
struct DiffViewOptions {
    bool oneFile = false, fullFile = true, fullFiles = false, moreContext = false;
    DiffSide side = DiffSide::Both;
    static constexpr size_t context = 3, moreContextLines = 10;
    bool full(bool files) const { return files ? fullFiles : fullFile; }
    void setFull(bool files, bool value) { (files ? fullFiles : fullFile) = value; }
    bool operator==(const DiffViewOptions& other) const {
        return oneFile == other.oneFile && fullFile == other.fullFile && fullFiles == other.fullFiles && moreContext == other.moreContext && side == other.side;
    }
    bool operator!=(const DiffViewOptions& other) const { return !(*this == other); }
};
class Viewer {
public:
    using State = ViewState;
    // Text-only popups omit line numbers and display complete wrapped lines.
    void create(HWND parent, HINSTANCE instance, bool textOnly = false);
    // Register on the body window as well as the project's tab strip.
    void setFileDropTarget(FileDropTarget* target);
    void setDpi(UINT dpi);
    void show(std::shared_ptr<const Document> document, const ResourceId& path, bool preserve = false, bool allowHtml = true);
    // Shows a large file's partial document. A newly opened one starts at its
    // first row; a reload follows the end only while the view follows it.
    // A large CSV's window may come with the buffer that owns document,
    // which makes its rows editable until another window is loaded.
    void showTail(std::shared_ptr<const Document> document, const ResourceId& path, bool preserve = false, std::shared_ptr<EditBuffer> buffer = {});
    void showFileWindow(std::shared_ptr<const Document> document, const ResourceId& path, uint64_t requestedOffset, std::shared_ptr<EditBuffer> buffer = {});
    // Redraws an edited window after it was saved, which moved its end.
    void refreshWindow();
    void cancelFileWindowRequest();
    // Exact line numbers for large-file windows. Without an index, windows of
    // files up to maxLineIndexBytes omit line numbers; larger files show the
    // byte offset of each line instead.
    void setLineIndex(std::shared_ptr<const FileLineIndex> index, bool counting);
    const Document* document() const { return document_.get(); }
    bool tailPreview() const { return document_ && document_->tail && !diff_; }
    // An edited window holds the only copy of its edits, so it neither loads
    // other windows nor follows the file until it is saved or undone.
    bool windowLocked() const { return tailPreview() && edit_ && (edit_->dirty() || edit_->saving); }
    bool tailPaused() const { return tailPreview() && (windowLocked() || pendingFileOffset_ || document_->tailEndOffset < document_->fileBytes || !atTail()); }
    // The view shows the end of its file, so reloads follow appended text.
    bool followsTail() const { return tailPreview() ? !tailPaused() : document_ && !diff_ && !html_.active() && atTail(); }
    void showRevision(std::shared_ptr<const Document> document, const DiffDocument& changes, const ResourceId& path, bool preserve = false);
    void edit(std::shared_ptr<EditBuffer> buffer, const ResourceId& path, bool preserve = false);
    void setGitBase(std::shared_ptr<const Document> before);
    void showImage(std::shared_ptr<const ImagePreview> image, const ResourceId& path);
    // Plays a video file in WebView2 in place of a document.
    void showVideo(const ResourceId& path);
    // Only a video occupies the WebView2 page without a document behind it.
    bool video() const { return html_.active() && !document_; }
    std::shared_ptr<EditBuffer> buffer() const { return edit_; }
    std::function<void()> changed, save, focused, diffLayoutChanged, statusChanged;
    // Esc that nothing in the viewer used. Returns true when it was handled.
    std::function<bool()> escaped;
    std::function<void()> tailRequested;
    // A diff showing one file at a time moved to another file by the user.
    std::function<void()> diffFileChanged;
    std::function<void(uint64_t)> fileWindowRequested;
    std::wstring textStatus() const;
    void showDiff(std::shared_ptr<const DiffDocument> document, const ResourceId& path, bool preserve = false);
    void editDiff(std::shared_ptr<EditBuffer> buffer, std::shared_ptr<const Document> before, const ResourceId& path, bool preserve = false);
    // External reloads follow the tail only when the old viewport was at EOF.
    void refreshBuffer(bool externalUpdate = false);
    void toggleDiffLayout();
    void setDiffLayout(bool inlineView);
    // The chosen layout. A one-sided diff is shown Inline whatever it is.
    bool diffInline() const { return inlineChoice_; }
    bool diffForcedInline() const { return diffOptions_.side != DiffSide::Both; }
    void setDiffOptions(const DiffViewOptions& options);
    const DiffViewOptions& diffOptions() const { return diffOptions_; }
    // Files of the shown multi-file diff, and the one shown one at a time.
    size_t diffFileCount() const { return diffSource_ ? diffSource_->files.size() : 0; }
    size_t diffFileIndex() const { return diffFile_; }
    void showDiffFile(size_t index);
    // The path, relative to the repository, of the file shown one at a time; empty otherwise.
    std::string shownDiffFile() const;
    void setWordWrap(bool enabled);
    bool wordWrap() const { return wordWrap_; }
    void message(const std::wstring& text, const ResourceId& path = {});
    void loading(const std::wstring& text, const ResourceId& path = {});
    State state() const;
    // state() plus, for a large file's table, its cells by file byte, which
    // restore() places in whichever window of the file is loaded.
    State sessionState() const;
    void restore(const State& state);
    size_t documentBytes() const;
    bool hasDocument() const { return document_ != nullptr || image_ != nullptr || video(); }
    std::optional<std::wstring> searchSeed() const;
    void find();
    void findNext(bool backwards = false);
    bool findKey(const MSG& message);
    bool selectSearch(size_t begin, size_t end, const std::string& query, bool matchCase, bool regex = false);
    bool htmlAvailable() const { return htmlAllowed_ && document_ && !diff_ && isHtmlExtension(path_.extension().native()); }
    void setHtmlPreview(bool enabled);
    bool htmlPreview() const { return html_.active(); }
    // A large file's window is shown as a read-only table of its records.
    bool csvAvailable() const { return !textOnly_ && (htmlAllowed_ || tailPreview()) && document_ && !diff_ && isCsvExtension(path_.extension().native()); }
    void setCsvTable(bool enabled);
    bool csvTable() const { return csv_.active(); }
    // A single CSV file's complete diff can be compared as two tables. The
    // choice stays with this pane for the diffs it shows next.
    bool csvDiffAvailable() const { return !textOnly_ && diff_ && diff_->files.empty() && isCsvExtension(path_.extension().native()); }
    void setCsvDiffTable(bool enabled);
    bool csvDiffTable() const { return csvDiff_.active(); }
    HWND window() const { return window_; }
private:
    static LRESULT CALLBACK procedure(HWND, UINT, WPARAM, LPARAM);
    // Table cells of a large file's window, kept by file byte so they survive
    // loading another window. A move places the caret rows after the
    // requested offset's record once that window arrives.
    // Cells outside the window keep their record's byte, row name and value.
    // The top row's byte keeps the rows on screen in place.
    struct CsvCarry {
        uint64_t anchor = 0, caret = 0, record = 0, top = 0; size_t anchorColumn = 0, column = 0; int left = 0; bool move = false, extend = false;
        std::wstring name, value;
    };
    std::optional<CsvCarry> present(std::shared_ptr<const Document> document, const ResourceId& path, bool preserve, bool allowHtml, std::shared_ptr<EditBuffer> buffer = {});
    bool loadsWindows() const { return fileWindowRequested && !windowLocked(); }
    // Keeps file byte mapping in step with an edited window's text.
    void windowEdited();
    CsvCarry captureCsv() const;
    void placeCsv(const CsvCarry& carry);
    CsvView::Mark csvMark(uint64_t byte, size_t column) const;
    void scrollTable(int vertical);
    bool moveTableCaret(int64_t rows, bool extend);
    void loadTableRows(int direction);
    bool atTail() const { return csv_.active() ? csv_.atBottom() : scrollRange_.atTail(top_); }
    uint64_t bomBytes() const { return document_->encoding.compare(0, 6, "UTF-16") == 0 ? 2u : 3u; }
    LRESULT handle(UINT, WPARAM, LPARAM);
    void paint();
    void paintGitMarks();
    RECT contentRect() const;
    void scrollbars(bool followTail = false);
    void scroll(int vertical, int horizontal);
    void seekFileByte(uint64_t offset);
    void requestFileWindow(uint64_t offset, int rows = 0, std::optional<CsvCarry> carry = std::nullopt);
    void indexFileBytes();
    uint64_t fileByteAt(size_t offset) const;
    size_t fileTextAt(uint64_t offset) const;
    uint64_t fileRowByte(int row) const;
    std::optional<uint64_t> lineBase() const;
    std::wstring lineLabel(size_t line, const std::optional<uint64_t>& base) const;
    void updateGutter();
    void extendSelection(int x, int y);
    void extendColumns(int x, int y);
    void clearColumns();
    void syncColumns();
    bool hasSelection() const;
    void replaceColumnSelection(std::string_view text, bool paste = false, ColumnErase erase = ColumnErase::None);
    void scrollSelection();
    void stopSelection();
    void stopLoading();
    void restoreTop(const State& state);
    size_t position(int x, int y, bool* trailing = nullptr, WordRange* word = nullptr) const;
    void copy();
    void cut();
    void replace(std::string text, bool paste = false);
    void outdent();
    void edited();
    void updateGitLines();
    bool editSelection(size_t& anchor, size_t& caret) const;
    void undo(bool redo);
    void selectAll();
    void moveCaret(WPARAM key, bool shift, bool ctrl);
    void caretPosition(bool reveal = false);
    void findLayout();
    void requestFind(bool navigate = false, bool backwards = false, bool reveal = true);
    void searchSlice();
    void searchingStatus();
    void revealMatch();
    void revealRange(TextMatch match);
    POINT caretPoint() const;
    POINT caretPoint(size_t offset, bool trailing) const;
    RECT inputRect() const;
    void htmlLayout();
    int visibleRows() const;
    // Shows source through the diff options, replacing diff_ and document_.
    void presentDiff(std::shared_ptr<const DiffDocument> source);
    // Shows the source again after an option changed, keeping the top line.
    void reshowDiff();
    void updateDiffLayout();
    // A caret on a working line the options omit moves to the nearest shown
    // working line, in the direction it moved first. Patch offsets.
    size_t shownCaret(size_t offset, bool forward) const;
    bool splitDiff() const { return diff_ && !inlineView_; }
    bool wrapping() const { return document_ && wordWrap_; }
    size_t diffRow(size_t visualRow) const { return wrapping() ? diffLayout_.row(visualRow).row : visualRow; }
    const DiffFile* stickyFile() const { return diff_ ? diff_->fileForRow(diffRow(static_cast<size_t>(top_)), inlineView_) : nullptr; }
    // A file title spans DiffDocument::titleRows pinned rows.
    int stickyRows(const DiffFile* file) const { return !file ? 0 : diff_->titles ? static_cast<int>(DiffDocument::titleRows) : 1; }
    // Rows the next file's heading has pushed the pinned heading up by.
    int stickyPush(const DiffFile* file) const;
    int stickyRows() const { const auto file = stickyFile(); return stickyRows(file) - stickyPush(file); }
    int textGutter() const { return diff_ && inlineView_ ? 2 * gutter_ : gutter_; }
    int contentTop() const { return findBar_.visible() ? header_ : 0; }
    size_t rowCount() const { return diff_ ? wrapping() ? diffLayout_.rows() : diff_->rowCount(inlineView_) : wrapping() ? textLayout_.rows() : document_->lines.size(); }
    HWND window_ = nullptr;
    FileDropTarget* fileDropTarget_ = nullptr;
    Renderer renderer_;
    HtmlPreview html_;
    CsvView csv_;
    CsvDiffView csvDiff_;
    bool csvDiffTable_ = true;
    // Shows or hides the table comparison for the current diff.
    void updateCsvDiff(bool preserve);
    ImeComposition ime_;
    FindBar findBar_;
    TextSearch search_;
    bool revealFind_ = false;
    // When the current search started. "Searching…" appears only after a
    // second, so quick searches and jumps keep the previous status.
    std::chrono::steady_clock::time_point findStarted_{};
    Scrollbars scrollbars_;
    UINT dpi_ = 96;
    int cellWidth_ = 8, cellHeight_ = 20, header_ = 34, gutter_ = 66, baseGutter_ = 66;
    int top_ = 0, left_ = 0, wheel_ = 0;
    EditorScrollRange scrollRange_;
    size_t anchor_ = 0, caret_ = 0;
    // inlineView_ is the layout shown; inlineChoice_ the one chosen.
    bool selecting_ = false, after_ = false, inlineView_ = true, inlineChoice_ = true;
    bool columnDragging_ = false, columnCaretAtEnd_ = true;
    size_t columnStartRow_ = 0, columnActive_ = 0;
    int columnStart_ = 0;
    std::vector<ColumnRange> columnRanges_;
    POINT selectionPoint_{};
    bool wordWrap_ = true, layoutDirty_ = true, caretTrailing_ = false;
    bool textOnly_ = false;
    bool tailWasPaused_ = false;
    std::optional<uint64_t> pendingFileOffset_;
    std::optional<CsvCarry> csvCarry_;
    // The cells last placed in the table, whose bytes stand for any selected
    // cell outside the loaded window.
    CsvCarry csvMarks_;
    int pendingFileRows_ = 0;
    // UTF-16 positions use original code units, while the displayed text is UTF-8.
    std::vector<uint32_t> fileLineBytes_;
    std::shared_ptr<const FileLineIndex> lineIndex_;
    bool lineCounting_ = false;
    TextLayout textLayout_;
    DiffLayout diffLayout_;
    static constexpr UINT_PTR caretTimer = 0x5056;
    static constexpr UINT_PTR findTimer = 0x5057;
    static constexpr UINT_PTR selectionTimer = 0x5058;
    static constexpr UINT_PTR loadingTimer = 0x5059;
    bool loading_ = false;
    bool htmlAllowed_ = true;
    ULONGLONG loadingDue_ = 0;
    bool caretVisible_ = false;
    std::shared_ptr<const Document> document_;
    std::shared_ptr<const ImagePreview> image_;
    std::shared_ptr<EditBuffer> edit_;
    wchar_t highSurrogate_ = 0;
    // diff_ is diffSource_ as the diff options show it.
    std::shared_ptr<const DiffDocument> diff_, diffSource_;
    DiffViewOptions diffOptions_;
    size_t diffFile_ = 0;
    std::shared_ptr<const Document> diffBefore_;
    std::shared_ptr<const Document> gitBefore_;
    std::vector<bool> gitChangedLines_;
    std::vector<LineChange> gitChangeRanges_;
    std::vector<DiffChange> diffChangeRanges_;
    ResourceId path_;
    std::wstring message_ = L"Open a folder to start\n\nSelect a file on the left. Run your AI CLI in the terminal below.";
};
}
