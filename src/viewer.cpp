#include "viewer.h"
#include "file_drop.h"
#include "selection_scroll.h"
#include "change_marks.h"
#include "file_byte_scroll.h"
#include "wheel_scroll.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <limits>
#include <stdexcept>
#include <imm.h>

namespace poppy {
namespace {
constexpr std::array<Color, 6> styles{foreground, rgb(191,151,220), rgb(151,195,121), rgb(107,129,145), rgb(224,192,128), rgb(231,112,118)};
constexpr Color removedBackground = rgb(62, 39, 45), addedBackground = rgb(36, 57, 44);
}
void Viewer::create(HWND parent, HINSTANCE instance, bool textOnly) {
    textOnly_ = textOnly;
    WNDCLASSW cls{}; cls.lpfnWndProc = procedure; cls.hInstance = instance; cls.lpszClassName = L"PoppyViewer"; cls.hCursor = LoadCursorW(nullptr, IDC_IBEAM);
    cls.style = CS_DBLCLKS;
    RegisterClassW(&cls);
    window_ = CreateWindowExW(0, cls.lpszClassName, L"Code viewer", WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN | WS_VSCROLL | WS_HSCROLL | WS_TABSTOP, 0, 0, 0, 0, parent, nullptr, instance, this);
    csv_.attach(window_, renderer_, scrollbars_);
    csv_.inset = [this] { return contentTop(); };
    csv_.changed = [this] {
        windowEdited();
        layoutDirty_ = true; updateGitLines(); requestFind(false, false, false);
        if (changed) changed();
        if (statusChanged) statusChanged();
    };
    csv_.save = [this] { if (save) save(); };
    csv_.statusChanged = [this] { if (statusChanged) statusChanged(); };
    csv_.rowLabel = [this](size_t offset) {
        const auto line = std::upper_bound(document_->lines.begin(), document_->lines.end(), offset) - document_->lines.begin() - 1;
        return lineLabel(static_cast<size_t>(std::max<ptrdiff_t>(0, line)), lineBase());
    };
    csv_.fileScroll = [this](SCROLLINFO& info, int rows, int page) {
        if (!tailPreview()) return;
        const auto viewportBytes = scaleFileBytes(static_cast<uint64_t>(page), static_cast<uint64_t>(std::max(1, rows)), document_->tailEndOffset - document_->tailOffset);
        const FileByteScroll range{document_->fileBytes, viewportBytes};
        const auto byte = pendingFileOffset_.value_or(!tailPaused() ? document_->fileBytes :
            csv_.valid() ? fileByteAt(csv_.rowOffset(static_cast<size_t>(csv_.top()))) : document_->tailOffset);
        info.nMin = 0; info.nMax = range.range() - 1; info.nPage = static_cast<UINT>(range.page()); info.nPos = range.position(byte);
    };
    csv_.moveRows = [this](int64_t rows, bool extend) { return moveTableCaret(rows, extend); };
    csv_.loadRows = [this](int direction) { loadTableRows(direction); };
    csvDiff_.attach(window_, renderer_, scrollbars_);
    csvDiff_.inset = [this] { return contentTop(); };
    csvDiff_.statusChanged = [this] { if (statusChanged) statusChanged(); };
    findBar_.create(window_, instance);
    findBar_.changed = [this] { requestFind(); };
    findBar_.navigate = [this](bool backwards) { findNext(backwards); };
    findBar_.focused = [this] { if (focused) focused(); };
    findBar_.closed = [this] {
        KillTimer(window_, findTimer); search_.query(""); csv_.clearFind();
        scrollbars(); caretPosition(); InvalidateRect(window_, nullptr, FALSE);
    };
    html_.changed = [this] { InvalidateRect(window_, nullptr, FALSE); };
    html_.focused = [this] { if (focused) focused(); };
    setDpi(GetDpiForWindow(parent));
}
void Viewer::setFileDropTarget(FileDropTarget* target) {
    if (target == fileDropTarget_) return;
    if (fileDropTarget_) {
        RevokeDragDrop(window_); fileDropTarget_->Release(); fileDropTarget_ = nullptr;
    }
    if (!target) return;
    const auto result = RegisterDragDrop(window_, target);
    if (FAILED(result)) throw std::runtime_error("Cannot register editor body file drops (HRESULT " + std::to_string(static_cast<unsigned long>(result)) + ").");
    target->AddRef(); fileDropTarget_ = target;
}
void Viewer::setDpi(UINT dpi) {
    stopSelection(); clearColumns();
    dpi_ = dpi;
    renderer_.setDpi(dpi);
    cellWidth_ = renderer_.cellWidth(); cellHeight_ = renderer_.textHeight() + MulDiv(3, dpi, 96);
    header_ = MulDiv(34, dpi, 96); baseGutter_ = MulDiv(textOnly_ ? 12 : 70, dpi, 96); updateGutter();
    findBar_.setDpi(dpi);
    csv_.setDpi(dpi);
    csvDiff_.setDpi(dpi);
    scrollbars(); findLayout(); htmlLayout(); caretPosition(); InvalidateRect(window_, nullptr, FALSE);
}
void Viewer::show(std::shared_ptr<const Document> d, const ResourceId& path, bool preserve, bool allowHtml) {
    present(std::move(d), path, preserve, allowHtml);
}
std::optional<Viewer::CsvCarry> Viewer::present(std::shared_ptr<const Document> d, const ResourceId& path, bool preserve, bool allowHtml, std::shared_ptr<EditBuffer> buffer) {
    // Successive windows of one large file keep Table / Source, the column
    // widths and the selected cells, which are remembered by file byte. An
    // edited window shown again keeps its cells by text offset instead.
    const bool window = d->tail && tailPreview() && path_ == path && d != document_;
    std::optional<CsvCarry> carry;
    // The cells on screen are current, including a drag's latest cell, unless
    // a pending caret move placed them: that move goes on from its capture.
    if (window && csv_.active() && csv_.valid()) carry = csvCarry_ && csvCarry_->move ? *csvCarry_ : captureCsv();
    csvCarry_.reset();
    // A cell drag goes on in the file's next window.
    const bool drag = window && csv_.active() && csv_.dragging();
    if (drag) csv_.holdDrag(true);
    const bool keep = (preserve || window) && path_ == path;
    const bool preview = preserve && path_ == path && htmlAvailable() ? html_.active() : true;
    const bool table = keep && csvAvailable() ? csv_.active() : true;
    const auto previous = preserve && document_ && !carry ? std::optional<State>(state()) : std::nullopt;
    csv_.hide(!keep);
    csvDiff_.hide(true);
    html_.hide();
    htmlAllowed_ = allowHtml;
    stopLoading();
    stopSelection(); clearColumns();
    ime_.cancel(window_);
    image_.reset(); renderer_.setImage({});
    edit_.reset(); diffBefore_.reset(); gitBefore_.reset(); gitChangedLines_ = {}; gitChangeRanges_ = {}; highSurrogate_ = 0;
    diffLayout_ = {}; layoutDirty_ = true; caretTrailing_ = false;
    if (path_ != path) { lineIndex_.reset(); lineCounting_ = false; }
    diff_.reset(); diffSource_.reset(); diffChangeRanges_ = {}; document_ = std::move(d); path_ = path; message_.clear();
    if (buffer && &buffer->document == document_.get()) edit_ = std::move(buffer);
    pendingFileOffset_.reset(); pendingFileRows_ = 0; indexFileBytes(); updateGutter();
    if (!preserve) { top_ = left_ = 0; anchor_ = caret_ = 0; after_ = false; }
    else { anchor_ = std::min(anchor_, document_->text.size()); caret_ = std::min(caret_, document_->text.size()); }
    scrollbars(); findLayout(); requestFind(false, false, false); caretPosition(); InvalidateRect(window_, nullptr, FALSE);
    if (previous) restore(*previous);
    if (preview) setHtmlPreview(true);
    if (table) setCsvTable(true);
    if (previous && csv_.active()) restore(*previous);
    if (carry && csv_.active()) placeCsv(*carry);
    if (drag) csv_.holdDrag(false);
    if (statusChanged) statusChanged();
    return carry;
}
Viewer::CsvCarry Viewer::captureCsv() const {
    // A cell outside the window keeps the bytes it was placed with rather
    // than the window edge it is drawn at.
    CsvCarry carry;
    carry.anchor = csv_.anchorSide() ? csvMarks_.anchor : fileByteAt(csv_.anchorOffset());
    carry.caret = csv_.caretSide() ? csvMarks_.caret : fileByteAt(csv_.caretOffset());
    carry.record = csv_.caretSide() ? csvMarks_.record : fileByteAt(csv_.rowOffset(csv_.caretRow()));
    carry.top = fileByteAt(csv_.rowOffset(static_cast<size_t>(csv_.top())));
    carry.anchorColumn = csv_.anchorColumn(); carry.column = csv_.caretColumn(); carry.left = csv_.left();
    carry.name = csv_.caretName(); carry.value = csv_.caretValue();
    return carry;
}
void Viewer::placeCsv(const CsvCarry& carry) {
    csvMarks_ = carry;
    csv_.selectMarks(csvMark(carry.anchor, carry.anchorColumn), csvMark(carry.caret, carry.column), carry.name, carry.value);
    // Keep the rows on screen in place, so a caret stepping past the old
    // window scrolls only as far as it must rather than from the new
    // window's first row. Rows beyond the new window leave its near end.
    const auto top = csvMark(carry.top, 0);
    csv_.scrollTo(top.side < 0 ? 0 : top.side > 0 ? std::numeric_limits<int>::max() / 2 : static_cast<int>(csv_.rowAt(top.offset)), carry.left);
}
CsvView::Mark Viewer::csvMark(uint64_t byte, size_t column) const {
    // Records dropped from either end of the window count as outside it.
    if (byte < document_->tailOffset || !csv_.rows()) return {-1, 0, column};
    if (byte >= document_->tailEndOffset) return {1, 0, column};
    const auto text = fileTextAt(byte);
    if (text < csv_.rowOffset(0)) return {-1, 0, column};
    if (text >= csv_.rowOffset(csv_.rows())) return {1, 0, column};
    return {0, text, column};
}
void Viewer::showRevision(std::shared_ptr<const Document> d, const DiffDocument& changes, const ResourceId& path, bool preserve) {
    show(std::move(d), path, preserve, false);
    gitChangeRanges_ = revisionAddedLines(changes, document_->lines.size());
    gitChangedLines_.assign(document_->lines.size(), false);
    for (const auto& range : gitChangeRanges_)
        std::fill(gitChangedLines_.begin() + range.begin, gitChangedLines_.begin() + range.end, true);
    InvalidateRect(window_, nullptr, FALSE);
}
void Viewer::showTail(std::shared_ptr<const Document> d, const ResourceId& path, bool preserve, std::shared_ptr<EditBuffer> buffer) {
    // Keep the old bounded snapshot while the user reads it. Replacing a
    // sliding window would otherwise change the text under their selection.
    if (preserve && path_ == path && tailPaused()) return;
    if (preserve && path_ == path && tailPreview() && document_->tailOffset == d->tailOffset &&
        document_->fileBytes == d->fileBytes && document_->text == d->text) return;
    // Opening never jumps to the end. A table tracks its own scroll position
    // rather than the text rows.
    const bool follow = preserve && path_ == path && followsTail();
    present(std::move(d), path, preserve, false, std::move(buffer));
    scrollbars(follow); caretPosition(); InvalidateRect(window_, nullptr, FALSE);
}
void Viewer::showFileWindow(std::shared_ptr<const Document> d, const ResourceId& path, uint64_t requestedOffset, std::shared_ptr<EditBuffer> buffer) {
    const int rows = path_ == path && pendingFileOffset_ == requestedOffset ? pendingFileRows_ : 0;
    const int horizontal = path_ == path ? left_ : 0;
    const bool follow = requestedOffset >= d->fileBytes && rows >= 0;
    const auto carry = present(std::move(d), path, false, false, std::move(buffer));
    const auto text = fileTextAt(requestedOffset);
    if (csv_.active()) {
        const auto row = static_cast<int64_t>(csv_.rowAt(text)) + rows;
        const auto last = static_cast<int64_t>(std::max<size_t>(1, csv_.rows())) - 1;
        if (carry && carry->move) {
            csv_.moveCaret(static_cast<size_t>(std::clamp<int64_t>(row, 0, last)), carry->column, carry->extend);
            if (follow) csv_.scrollToBottom();
        } else if (follow) csv_.scrollToBottom();
        else csv_.scrollTo(static_cast<int>(std::clamp<int64_t>(row, 0, last)));
        scrollbars(); InvalidateRect(window_, nullptr, FALSE);
        if (statusChanged) statusChanged();
        return;
    }
    const int row = wrapping() ? static_cast<int>(textLayout_.rowForOffset(*document_, text)) :
        static_cast<int>(std::upper_bound(document_->lines.begin(), document_->lines.end(), text) - document_->lines.begin() - 1);
    top_ = static_cast<int>(std::clamp<int64_t>(static_cast<int64_t>(row) + rows, 0, scrollRange_.maximumTop()));
    left_ = horizontal;
    scrollbars(follow); caretPosition(); InvalidateRect(window_, nullptr, FALSE);
    if (statusChanged) statusChanged();
}
void Viewer::windowEdited() {
    if (!tailPreview()) return;
    indexFileBytes();
    // A window read for an earlier position would replace the edits.
    if (windowLocked() && pendingFileOffset_) cancelFileWindowRequest();
}
void Viewer::refreshWindow() {
    if (!tailPreview()) return;
    windowEdited(); scrollbars(); InvalidateRect(window_, nullptr, FALSE);
    if (statusChanged) statusChanged();
}
void Viewer::cancelFileWindowRequest() {
    pendingFileOffset_.reset(); pendingFileRows_ = 0; csvCarry_.reset();
    scrollbars(); InvalidateRect(window_, nullptr, FALSE);
}
void Viewer::setLineIndex(std::shared_ptr<const FileLineIndex> index, bool counting) {
    if (lineIndex_ == index && lineCounting_ == counting) return;
    lineIndex_ = std::move(index); lineCounting_ = counting;
    InvalidateRect(window_, nullptr, FALSE);
    if (statusChanged) statusChanged();
}
std::optional<uint64_t> Viewer::lineBase() const {
    if (!tailPreview() || !lineIndex_ || lineIndex_->format != lineFormat(document_->encoding) || lineIndex_->bytes > document_->fileBytes) return std::nullopt;
    return lineIndex_->linesBefore(document_->tailOffset, document_->tailChunkLines);
}
std::wstring Viewer::lineLabel(size_t line, const std::optional<uint64_t>& base) const {
    if (!tailPreview()) return std::to_wstring(line + 1);
    if (document_->fileBytes > maxLineIndexBytes) return std::to_wstring(fileByteAt(document_->lines[line]));
    return base ? std::to_wstring(*base + line + 1) : std::wstring{};
}
void Viewer::updateGutter() {
    const int previous = gutter_;
    gutter_ = baseGutter_;
    // Line numbers and byte offsets never exceed the file size. Size the
    // gutter for it once so counting lines or scrolling never reflows text.
    if (!textOnly_ && tailPreview()) {
        const auto digits = static_cast<int>(std::to_string(document_->fileBytes + 1).size());
        gutter_ = std::max(baseGutter_, digits * cellWidth_ + MulDiv(22, dpi_, 96));
    }
    if (gutter_ != previous) layoutDirty_ = true;
}
void Viewer::indexFileBytes() {
    fileLineBytes_.clear();
    if (!tailPreview() || document_->encoding.compare(0, 6, "UTF-16") != 0) return;
    fileLineBytes_.reserve(document_->lines.size()); fileLineBytes_.push_back(0);
    uint32_t bytes = 0;
    for (size_t at = 0; at < document_->text.size();) {
        const auto ch = decodeUtf8(document_->text, at);
        bytes += ch >= 0x10000 ? 4 : 2;
        if (ch == '\n') fileLineBytes_.push_back(bytes);
    }
}
uint64_t Viewer::fileByteAt(size_t offset) const {
    offset = std::min(offset, document_->text.size());
    if (fileLineBytes_.empty()) {
        return document_->tailOffset + scaleFileBytes(offset, document_->text.size(), document_->tailEndOffset - document_->tailOffset);
    }
    const auto row = static_cast<size_t>(std::upper_bound(document_->lines.begin(), document_->lines.end(), offset) - document_->lines.begin() - 1);
    uint64_t bytes = fileLineBytes_[row];
    for (size_t at = document_->lines[row]; at < offset;) bytes += decodeUtf8(document_->text, at) >= 0x10000 ? 4 : 2;
    return std::min(document_->tailEndOffset, document_->tailOffset + bytes);
}
size_t Viewer::fileTextAt(uint64_t offset) const {
    if (offset <= document_->tailOffset) return 0;
    if (offset >= document_->tailEndOffset) return document_->text.size();
    const uint64_t bytes = offset - document_->tailOffset;
    if (fileLineBytes_.empty()) return static_cast<size_t>(scaleFileBytes(bytes, document_->tailEndOffset - document_->tailOffset, document_->text.size()));
    const auto row = static_cast<size_t>(std::upper_bound(fileLineBytes_.begin(), fileLineBytes_.end(), bytes) - fileLineBytes_.begin() - 1);
    uint64_t position = fileLineBytes_[row]; size_t at = document_->lines[row];
    while (at < document_->text.size() && position < bytes) {
        size_t next = at; const auto ch = decodeUtf8(document_->text, next);
        const auto count = ch >= 0x10000 ? 4u : 2u;
        if (count > bytes - position) break;
        at = next; position += count;
    }
    return at;
}
uint64_t Viewer::fileRowByte(int row) const {
    if (row < 0) return document_->tailOffset;
    if (static_cast<size_t>(row) >= rowCount()) return document_->tailEndOffset;
    if (!wrapping()) return fileByteAt(document_->lines[static_cast<size_t>(row)]);
    const auto wrapped = textLayout_.row(*document_, static_cast<size_t>(row));
    return fileByteAt(document_->lines[wrapped.line] + wrapped.begin);
}
void Viewer::requestFileWindow(uint64_t offset, int rows, std::optional<CsvCarry> carry) {
    if (!fileWindowRequested) return;
    // Cells are captured from the current window, which stays loaded until
    // the reply, so a superseding request may reuse the earlier capture.
    if (!carry && csv_.active() && csv_.valid()) { carry = csvCarry_ ? *csvCarry_ : captureCsv(); carry->move = false; }
    csvCarry_ = carry;
    pendingFileOffset_ = offset; pendingFileRows_ = rows;
    scrollbars(); InvalidateRect(window_, nullptr, FALSE);
    fileWindowRequested(*pendingFileOffset_);
}
void Viewer::seekFileByte(uint64_t offset) {
    if (!tailPreview()) return;
    revealFind_ = false;
    // An explicit seek supersedes any outstanding read, including when the
    // destination lies in the old cache, so its reply cannot undo this move.
    if (loadsWindows() && (pendingFileOffset_ || offset < document_->tailOffset ||
        offset >= document_->tailEndOffset)) {
        requestFileWindow(offset); UpdateWindow(window_); return;
    }
    const bool wasPaused = tailPaused();
    const size_t text = fileTextAt(offset);
    if (csv_.active()) {
        if (offset >= document_->fileBytes) csv_.scrollToBottom();
        else csv_.scrollTo(static_cast<int>(csv_.rowAt(text)));
        scrollbars();
        if (wasPaused && !tailPaused() && tailRequested) tailRequested();
        UpdateWindow(window_); return;
    }
    top_ = wrapping() ? static_cast<int>(textLayout_.rowForOffset(*document_, text)) :
        static_cast<int>(std::upper_bound(document_->lines.begin(), document_->lines.end(), text) - document_->lines.begin() - 1);
    scrollbars(offset >= document_->fileBytes); caretPosition(); InvalidateRect(window_, nullptr, FALSE);
    if (wasPaused && !tailPaused() && tailRequested) tailRequested();
    UpdateWindow(window_);
}
void Viewer::edit(std::shared_ptr<EditBuffer> buffer, const ResourceId& path, bool preserve) {
    const auto before = edit_ == buffer && path_ == path ? gitBefore_ : nullptr;
    show(std::shared_ptr<const Document>(buffer, &buffer->document), path, preserve);
    edit_ = std::move(buffer); caretPosition();
    if (csv_.active()) csv_.buffer(edit_);
    setGitBase(before);
}
void Viewer::setGitBase(std::shared_ptr<const Document> before) {
    gitBefore_ = std::move(before); updateGitLines();
    InvalidateRect(window_, nullptr, FALSE);
}
void Viewer::updateGitLines() {
    gitChangeRanges_.clear();
    gitChangedLines_ = gitBefore_ && document_ && !diff_ ? changedWorkingLines(*gitBefore_, *document_, &gitChangeRanges_) : std::vector<bool>{};
}
void Viewer::showDiff(std::shared_ptr<const DiffDocument> d, const ResourceId& path, bool preserve) {
    pendingFileOffset_.reset(); pendingFileRows_ = 0; fileLineBytes_.clear(); csvCarry_.reset();
    csv_.hide(true);
    // A reload of the same file keeps the table comparison's cells.
    const bool keepTable = preserve && path_ == path && csvDiff_.active();
    csvDiff_.hide(!keepTable);
    html_.hide();
    stopLoading();
    stopSelection(); clearColumns();
    ime_.cancel(window_);
    image_.reset(); renderer_.setImage({});
    auto previous = preserve && document_ ? std::optional<State>(state()) : std::nullopt;
    edit_.reset(); diffBefore_.reset(); gitBefore_.reset(); gitChangedLines_ = {}; gitChangeRanges_ = {}; highSurrogate_ = 0;
    textLayout_ = {}; layoutDirty_ = true; caretTrailing_ = false;
    // A reload keeps showing the same file of a multi-file diff.
    if (!preserve || !diff_) diffFile_ = 0;
    else if (diffSource_ && diffFile_ < diffSource_->files.size()) {
        const auto& shown = diffSource_->files[diffFile_].path;
        for (size_t i = 0; i < d->files.size(); ++i) if (d->files[i].path == shown) { diffFile_ = i; break; }
    }
    if (previous) previous->diffFile = diffFile_;
    // Share the patch snapshot; both panes only keep references to its lines.
    presentDiff(std::move(d)); path_ = path; message_.clear();
    if (!preserve) { top_ = left_ = 0; anchor_ = caret_ = 0; after_ = false; }
    else { anchor_ = std::min(anchor_, document_->text.size()); caret_ = std::min(caret_, document_->text.size()); }
    updateCsvDiff(keepTable);
    scrollbars(); findLayout(); requestFind(false, false, false); caretPosition(); InvalidateRect(window_, nullptr, FALSE);
    if (previous) restore(*previous);
    if (statusChanged) statusChanged();
}
void Viewer::updateCsvDiff(bool preserve) {
    if (!csvDiffTable_ || !csvDiffAvailable()) { csvDiff_.hide(true); return; }
    findBar_.close(); KillTimer(window_, findTimer); search_.query("");
    KillTimer(window_, caretTimer); caretVisible_ = false;
    csvDiff_.show(std::make_shared<CsvComparison>(compareCsv(*diffSource_)), preserve);
}
void Viewer::setCsvDiffTable(bool enabled) {
    csvDiffTable_ = enabled;
    if (!csvDiffAvailable() || enabled == csvDiff_.active()) return;
    stopSelection(); clearColumns(); ime_.cancel(window_);
    if (enabled) updateCsvDiff(false);
    else { csvDiff_.hide(true); layoutDirty_ = true; }
    scrollbars(); findLayout(); caretPosition();
    InvalidateRect(window_, nullptr, FALSE);
    if (diffLayoutChanged) diffLayoutChanged();
    if (statusChanged) statusChanged();
}
void Viewer::editDiff(std::shared_ptr<EditBuffer> buffer, std::shared_ptr<const Document> before, const ResourceId& path, bool preserve) {
    const auto anchor = preserve && diff_ && edit_ == buffer && after_ ? diff_->workingOffset(anchor_) : std::nullopt;
    const auto caret = preserve && diff_ && edit_ == buffer && after_ ? diff_->workingOffset(caret_) : std::nullopt;
    auto comparison = std::make_shared<DiffDocument>(workingDiff(*before, buffer->document));
    showDiff(std::move(comparison), path, preserve);
    edit_ = std::move(buffer); diffBefore_ = std::move(before);
    if (!preserve) { anchor_ = caret_ = shownCaret(diff_->patchOffset(0), true); after_ = true; }
    else if (anchor && caret) { anchor_ = diff_->patchOffset(*anchor); caret_ = diff_->patchOffset(*caret); after_ = true; }
    caretPosition();
}
void Viewer::refreshBuffer(bool externalUpdate) {
    if (!edit_) return;
    stopSelection(); clearColumns(); windowEdited();
    if (csv_.active()) {
        csv_.refresh(); updateGitLines(); layoutDirty_ = true; requestFind(false, false, false);
        if (statusChanged) statusChanged();
        return;
    }
    // The shared document has already changed; use the previous layout's
    // range, including padding, before rebuilding wrapped rows.
    const bool followTail = externalUpdate && !diff_ && !html_.active() &&
        scrollRange_.atTail(top_);
    if (diff_) {
        const auto previous = state();
        const auto anchor = diff_->workingOffset(anchor_), caret = diff_->workingOffset(caret_);
        presentDiff(std::make_shared<DiffDocument>(workingDiff(*diffBefore_, edit_->document)));
        if (csvDiff_.active()) updateCsvDiff(true);
        anchor_ = anchor ? diff_->patchOffset(*anchor) : std::min(anchor_, document_->text.size());
        caret_ = caret ? diff_->patchOffset(*caret) : std::min(caret_, document_->text.size());
        layoutDirty_ = true; scrollbars(); restoreTop(previous);
    } else {
        anchor_ = std::min(anchor_, document_->text.size()); caret_ = std::min(caret_, document_->text.size());
        updateGitLines();
    }
    layoutDirty_ = true; requestFind(false, false, false); scrollbars(followTail); caretPosition(); InvalidateRect(window_, nullptr, FALSE);
}
void Viewer::message(const std::wstring& text, const ResourceId& path) {
    pendingFileOffset_.reset(); pendingFileRows_ = 0; fileLineBytes_.clear(); csvCarry_.reset();
    csv_.hide(true);
    csvDiff_.hide(true);
    html_.hide();
    stopLoading();
    stopSelection(); clearColumns();
    ime_.cancel(window_);
    image_.reset(); renderer_.setImage({});
    findBar_.close(); KillTimer(window_, findTimer); search_.query("");
    edit_.reset(); diffBefore_.reset(); gitBefore_.reset(); gitChangedLines_ = {}; gitChangeRanges_ = {}; highSurrogate_ = 0;
    textLayout_ = {}; diffLayout_ = {}; layoutDirty_ = true; caretTrailing_ = false;
    diff_.reset(); diffSource_.reset(); diffChangeRanges_ = {}; document_.reset(); path_ = path; message_ = text; top_ = left_ = 0; anchor_ = caret_ = 0; after_ = false;
    scrollbars(); caretPosition(); InvalidateRect(window_, nullptr, FALSE);
    if (statusChanged) statusChanged();
}
void Viewer::loading(const std::wstring& text, const ResourceId& path) {
    // Repository discovery and diff loading are one continuous wait for a tab.
    if (loading_ && path_ == path) {
        message_ = text;
        if (!loadingDue_) InvalidateRect(window_, nullptr, FALSE);
        return;
    }
    // Release the previous document immediately so it cannot still be edited.
    message(L"", path);
    message_ = text; loading_ = true; loadingDue_ = GetTickCount64() + 1000;
    SetTimer(window_, loadingTimer, 1000, nullptr);
}
void Viewer::stopLoading() {
    if (window_) KillTimer(window_, loadingTimer);
    loading_ = false; loadingDue_ = 0;
}
void Viewer::showImage(std::shared_ptr<const ImagePreview> image, const ResourceId& path) {
    message(L"", path);
    image_ = std::move(image); renderer_.setImage(image_);
    InvalidateRect(window_, nullptr, FALSE);
    if (statusChanged) statusChanged();
}
void Viewer::showVideo(const ResourceId& path) {
    message(L"", path);
    html_.showVideo(window_, path_, {});
    scrollbars(); htmlLayout();
    InvalidateRect(window_, nullptr, FALSE);
    if (statusChanged) statusChanged();
}
void Viewer::htmlLayout() {
    html_.layout(Scrollbars::contentRect(window_));
}
void Viewer::setHtmlPreview(bool enabled) {
    if (!htmlAvailable() || enabled == html_.active()) return;
    stopSelection(); clearColumns(); ime_.cancel(window_); findBar_.close();
    if (enabled) html_.show(window_, path_, {});
    else html_.hide();
    scrollbars(); findLayout(); htmlLayout(); caretPosition();
    InvalidateRect(window_, nullptr, FALSE);
    if (!enabled) SetFocus(window_);
    if (statusChanged) statusChanged();
}
void Viewer::setCsvTable(bool enabled) {
    if (!csvAvailable() || enabled == csv_.active()) return;
    const auto previous = state();
    // Both views search the same document, so the find bar stays open.
    stopSelection(); clearColumns(); ime_.cancel(window_); KillTimer(window_, findTimer);
    if (enabled) {
        csv_.show(document_, true); csv_.buffer(edit_); csv_.restore(previous);
        KillTimer(window_, caretTimer); caretVisible_ = false;
    } else {
        csv_.hide(); layoutDirty_ = true;
        auto source = previous; source.left = 0;
        scrollbars(); restore(source);
    }
    findLayout(); requestFind(false, false, false);
    InvalidateRect(window_, nullptr, FALSE);
    if (statusChanged) statusChanged();
}
std::wstring Viewer::textStatus() const {
    if (image_) return std::to_wstring(image_->width) + L" × " + std::to_wstring(image_->height) + L" px";
    if (video()) return L"VIDEO";
    // A Git patch does not describe the source files' encoding or line endings.
    if (csvDiff_.active()) return csvDiff_.status();
    if (!document_ || diff_) return {};
    const auto newline = document_->text.find('\n');
    const bool crlf = newline != std::string::npos && newline > 0 && document_->text[newline - 1] == '\r';
    std::wstring lines;
    if (tailPreview()) {
        if (document_->fileBytes > maxLineIndexBytes) lines = L"BYTE OFFSETS (over 4 GiB)  ·  ";
        else if (lineIndex_ && lineIndex_->bytes == document_->fileBytes && lineBase()) lines = std::to_wstring(lineIndex_->lines + 1) + L" lines  ·  ";
        else if (lineCounting_) lines = L"Counting lines…  ·  ";
    }
    const auto access = !edit_ ? L"LARGE FILE · READ ONLY  ·  " : windowLocked() ? L"LARGE FILE · UNSAVED · Ctrl+S: save, then other rows load  ·  " : L"LARGE FILE · LOADED ROWS EDITABLE  ·  ";
    const auto mode = tailPreview() ? access + (csv_.active() ? csv_.status() + L"  ·  " : L"") + lines + formatByteSize(document_->tailOffset) + L"–" +
        formatByteSize(document_->tailEndOffset) + L" / " + formatByteSize(document_->fileBytes) + L"  ·  " :
        csv_.active() ? csv_.status() + L"  ·  " : L"";
    return mode +
        wide(document_->encoding) + (crlf ? L"  ·  CRLF" : L"  ·  LF");
}
Viewer::State Viewer::sessionState() const {
    auto saved = state();
    // Offsets in the loaded window mean nothing once another window of the
    // file is loaded, so a large file's rows and cells are kept by file byte.
    // An edited window's text no longer matches the file's bytes, and only
    // this buffer holds it, so its cells stay by text offset.
    if (!tailPreview() || windowLocked()) return saved;
    if (csv_.active()) {
        if (!csv_.valid()) return saved;
        const auto carry = captureCsv();
        saved.left = carry.left;
        saved.file = State::FileCells{carry.top, carry.record, carry.anchor, carry.caret, carry.anchorColumn, carry.column};
    } else {
        const auto caret = fileByteAt(caret_);
        saved.file = State::FileCells{fileRowByte(top_), caret, fileByteAt(anchor_), caret};
    }
    saved.file->end = followsTail();
    return saved;
}
Viewer::State Viewer::state() const {
    if (csv_.active()) return csv_.state();
    if (wrapping() && diff_ && diffLayout_.rows()) {
        const auto display = diffLayout_.row(static_cast<size_t>(top_));
        const auto change = diff_->displayRow(display.row, inlineView_);
        bool after = inlineView_ ? change.after.number != 0 : after_;
        const auto source = after ? change.after : change.before;
        // Padding on a shorter split side still needs a source position on
        // the longer side so resizing or switching layouts keeps this row.
        if (!source.number || display.continuation >= wrappedLineRows(diff_->line(source), diffLayout_.columns())) after = !after;
        const auto row = diffLayout_.textRow(*diff_, static_cast<size_t>(top_), after);
        State result{static_cast<int>(diff_->mapRow(display.row, inlineView_, true, after)), 0, anchor_, caret_, after_, row.begin};
        result.diffFile = diffFile_; return result;
    }
    if (wrapping() && !diff_ && textLayout_.rows()) {
        const auto row = textLayout_.row(*document_, static_cast<size_t>(top_));
        return {static_cast<int>(row.line), 0, anchor_, caret_, after_, row.begin};
    }
    // Inline row indices retain both sides without storing a layout per tab.
    const int top = diff_ ? static_cast<int>(diff_->mapRow(static_cast<size_t>(top_), inlineView_, true, after_)) : top_;
    State result{top, left_, anchor_, caret_, after_};
    result.diffFile = diff_ ? diffFile_ : 0; return result;
}
void Viewer::restoreTop(const State& state) {
    if (!document_) return;
    top_ = diff_ ? static_cast<int>(diff_->mapRow(static_cast<size_t>(std::max(0, state.top)), true, inlineView_, state.after)) : state.top;
    if (wrapping() && diff_ && diff_->rowCount(true)) {
        const auto row = diff_->displayRow(std::min(static_cast<size_t>(std::max(0, state.top)), diff_->rowCount(true) - 1), true);
        top_ = static_cast<int>(diffLayout_.rowForOffset(*diff_, static_cast<size_t>(top_), state.wrapOffset, row.after.number != 0));
    } else if (wrapping() && !diff_ && !document_->lines.empty()) {
        const size_t line = std::min(static_cast<size_t>(std::max(0, state.top)), document_->lines.size() - 1);
        top_ = static_cast<int>(textLayout_.rowForOffset(*document_, document_->lines[line] + std::min(state.wrapOffset, document_->line(line).size())));
    }
}
void Viewer::restore(const State& state) {
    if (!document_) return;
    stopSelection(); clearColumns(); wheel_ = 0;
    // File bytes name cells of a large file only. A file that has since
    // shrunk to an editable document opens at its start instead.
    if (state.file && !tailPreview()) { restore(State{}); return; }
    if (csv_.active()) {
        if (!state.file || !csv_.valid()) { csv_.restore(state); return; }
        // Cells outside the loaded window keep their bytes and columns.
        CsvCarry carry;
        carry.top = state.file->top; carry.record = state.file->record;
        carry.anchor = state.file->anchor; carry.caret = state.file->caret;
        carry.anchorColumn = state.file->anchorColumn; carry.column = state.file->caretColumn; carry.left = state.left;
        placeCsv(carry);
        if (state.file->end && document_->tailEndOffset >= document_->fileBytes) csv_.scrollToBottom();
        scrollbars(); InvalidateRect(window_, nullptr, FALSE);
        if (statusChanged) statusChanged();
        return;
    }
    if (state.file && !document_->lines.empty()) {
        // The source view of a large file's window places its rows by file byte too.
        auto source = state;
        const auto top = fileTextAt(state.file->top);
        source.top = static_cast<int>(std::upper_bound(document_->lines.begin(), document_->lines.end(), top) - document_->lines.begin()) - 1;
        source.wrapOffset = top - document_->lines[static_cast<size_t>(std::max(0, source.top))];
        source.anchor = fileTextAt(state.file->anchor); source.caret = fileTextAt(state.file->caret); source.file.reset();
        restore(source);
        if (state.file->end && document_->tailEndOffset >= document_->fileBytes) { scrollbars(true); caretPosition(); }
        return;
    }
    // A tab shown one file at a time returns to the file it showed.
    if (diff_ && diffOptions_.oneFile && state.diffFile != diffFile_ && state.diffFile < diffFileCount()) {
        diffFile_ = state.diffFile; presentDiff(diffSource_); scrollbars();
    }
    restoreTop(state);
    caretTrailing_ = false;
    left_ = state.left; after_ = state.after;
    anchor_ = std::min(state.anchor, document_->text.size()); caret_ = std::min(state.caret, document_->text.size());
    if (diff_ && edit_ && !anchor_ && !caret_) { anchor_ = caret_ = shownCaret(diff_->patchOffset(0), true); after_ = true; }
    requestFind(false, false, false);
    scrollbars(); caretPosition(); InvalidateRect(window_, nullptr, FALSE);
}
void Viewer::setWordWrap(bool enabled) {
    if (wordWrap_ == enabled) return;
    stopSelection(); clearColumns();
    const auto previous = state();
    wordWrap_ = enabled; layoutDirty_ = true;
    scrollbars(); findLayout();
    if (document_) { restore(previous); if (edit_ && GetFocus() == window_) caretPosition(true); }
    else if (window_) InvalidateRect(window_, nullptr, FALSE);
}
void Viewer::toggleDiffLayout() { if (diff_) setDiffLayout(!inlineChoice_); }
void Viewer::setDiffLayout(bool inlineView) {
    if (inlineChoice_ == inlineView) return;
    inlineChoice_ = inlineView;
    updateDiffLayout();
    if (diffLayoutChanged) diffLayoutChanged();
}
void Viewer::updateDiffLayout() {
    const bool inlineView = inlineChoice_ || diffForcedInline();
    if (inlineView_ == inlineView) return;
    stopSelection(); clearColumns();
    const auto previous = state();
    inlineView_ = inlineView; layoutDirty_ = true;
    if (diff_) diffChangeRanges_ = changedDiffRows(*diff_, inlineView_);
    stopSelection();
    scrollbars();
    if (diff_) { restoreTop(previous); scrollbars(); }
    caretPosition(); InvalidateRect(window_, nullptr, FALSE);
}
void Viewer::presentDiff(std::shared_ptr<const DiffDocument> source) {
    diffSource_ = std::move(source);
    const size_t files = diffSource_->files.size();
    diffFile_ = files ? std::min(diffFile_, files - 1) : 0;
    const bool oneFile = diffOptions_.oneFile && files > 1;
    std::shared_ptr<const DiffDocument> shown = diffSource_;
    const bool full = diffOptions_.full(files != 0);
    if (oneFile || diffOptions_.side != DiffSide::Both || !full) {
        // The copy keeps the whole patch, so offsets, numbers and lexer states stay.
        auto view = std::make_shared<DiffDocument>(*diffSource_);
        if (oneFile) selectDiffFile(*view, diffFile_);
        filterDiffSide(*view, diffOptions_.side);
        if (!full) limitDiffContext(*view, diffOptions_.moreContext ? DiffViewOptions::moreContextLines : DiffViewOptions::context);
        shown = std::move(view);
    }
    document_ = std::shared_ptr<const Document>(shown, &shown->patch); diff_ = std::move(shown);
    diffChangeRanges_ = changedDiffRows(*diff_, inlineView_);
    layoutDirty_ = true;
}
void Viewer::reshowDiff() {
    stopSelection(); clearColumns();
    // Rows come and go; the first line at or after the top patch line stays on top.
    const size_t shown = diff_->rowCount(inlineView_);
    const size_t patchRow = shown ? inlinePatchRow(*diff_, diff_->mapRow(std::min(diffRow(static_cast<size_t>(std::max(0, top_))), shown - 1), inlineView_, true, after_)) : 0;
    presentDiff(diffSource_);
    const bool inlineView = inlineChoice_ || diffForcedInline();
    if (inlineView_ != inlineView) { inlineView_ = inlineView; diffChangeRanges_ = changedDiffRows(*diff_, inlineView_); }
    scrollbars();
    State top;
    const size_t rows = diff_->rowCount(true);
    top.top = static_cast<int>(rows ? std::min(inlineRowAtPatch(*diff_, patchRow), rows - 1) : 0);
    top.after = after_;
    restoreTop(top); scrollbars();
    findLayout(); requestFind(false, false, false);
    caretPosition(); InvalidateRect(window_, nullptr, FALSE);
    if (statusChanged) statusChanged();
}
void Viewer::setDiffOptions(const DiffViewOptions& options) {
    if (options == diffOptions_) return;
    // Turning on one file at a time shows the file at the top.
    if (options.oneFile && !diffOptions_.oneFile && diffSource_) {
        if (const auto file = stickyFile()) for (size_t i = 0; i < diffSource_->files.size(); ++i)
            if (diffSource_->files[i].path == file->path) { diffFile_ = i; break; }
    }
    const bool oneFileStarted = options.oneFile && !diffOptions_.oneFile;
    diffOptions_ = options;
    if (diff_ && !csvDiff_.active()) reshowDiff();
    else {
        if (diff_) presentDiff(diffSource_);
        inlineView_ = inlineChoice_ || diffForcedInline();
        if (diff_) diffChangeRanges_ = changedDiffRows(*diff_, inlineView_);
        if (window_) InvalidateRect(window_, nullptr, FALSE);
    }
    if (oneFileStarted && diffFileChanged && !shownDiffFile().empty()) diffFileChanged();
}
void Viewer::showDiffFile(size_t index) {
    if (!diff_ || csvDiff_.active() || !diffOptions_.oneFile || index >= diffFileCount() || index == diffFile_) return;
    stopSelection(); clearColumns();
    diffFile_ = index; presentDiff(diffSource_);
    top_ = 0; scrollbars(); findLayout(); requestFind(false, false, false);
    caretPosition(); InvalidateRect(window_, nullptr, FALSE);
    if (statusChanged) statusChanged();
    if (diffFileChanged) diffFileChanged();
}
std::string Viewer::shownDiffFile() const {
    if (!diff_ || csvDiff_.active() || !diffOptions_.oneFile || diffFile_ >= diffFileCount() || diffFileCount() < 2) return {};
    return diffSource_->files[diffFile_].path;
}
RECT Viewer::contentRect() const {
    auto rect = Scrollbars::contentRect(window_);
    // Reserve the same strip in source and diff views, including before an
    // asynchronous Git base arrives, so loading it never reflows the source.
    if (document_ && !html_.active()) rect.right = std::max(0L, rect.right - MulDiv(4, dpi_, 96));
    return rect;
}
int Viewer::visibleRows() const { const auto r = contentRect(); return std::max(1, (static_cast<int>(r.bottom) - contentTop()) / cellHeight_); }
void Viewer::scrollbars(bool followTail) {
    if (!window_) return;
    if (csvDiff_.active()) { csvDiff_.layout(); return; }
    if (csv_.active()) {
        if (followTail) csv_.scrollToBottom();
        csv_.layout(); tailWasPaused_ = tailPaused(); return;
    }
    if (html_.active()) {
        SCROLLINFO info{sizeof(info), SIF_RANGE | SIF_PAGE | SIF_POS, 0, 0, 1, 0, 0};
        SetScrollInfo(window_, SB_VERT, &info, FALSE); SetScrollInfo(window_, SB_HORZ, &info, FALSE);
        return;
    }
    const int cols = document_ ? static_cast<int>(diff_ ? diff_->maxColumns : document_->maxColumns) : 1;
    std::optional<State> reflow;
    // Each bar can change the space available to the other.
    for (int pass = 0; pass < 3; ++pass) {
        const auto r = contentRect();
        const int width = splitDiff() ? (static_cast<int>(r.right) - 1) / 2 : static_cast<int>(r.right);
        const int pageRows = visibleRows(), pageCols = std::max(1, (width - textGutter()) / cellWidth_);
        if (wrapping()) {
            // Leave room for the caret after the final cell of a full row.
            const int columns = std::max(1, (width - textGutter() - 2) / cellWidth_);
            if (layoutDirty_ || (diff_ ? diffLayout_.columns() : textLayout_.columns()) != columns) {
                if (!layoutDirty_ && !reflow && rowCount()) reflow = state();
                if (diff_) diffLayout_.build(*diff_, inlineView_, columns);
                else textLayout_.build(*document_, columns, textOnly_ ? std::numeric_limits<int>::max() : static_cast<int>(maxLineColumns));
                layoutDirty_ = false;
                if (reflow) restoreTop(*reflow);
            }
        }
        const int rows = document_ ? static_cast<int>(rowCount()) : 0;
        // All Changes keeps a filename above the last source row. Text-only
        // message popups retain their compact scroll range.
        int pinned = 0;
        if (diff_ && rows && diff_->fileForRow(diffRow(rows - 1), inlineView_)) for (const auto& file : diff_->files) pinned = std::max(pinned, stickyRows(&file));
        scrollRange_ = {rows, pageRows, document_ && !textOnly_, pinned};
        top_ = followTail ? scrollRange_.maximumTop() : std::clamp(top_, 0, scrollRange_.maximumTop());
        left_ = std::clamp(left_, 0, std::max(0, cols - pageCols));
        if (wrapping()) left_ = 0;
        SCROLLINFO vertical{sizeof(vertical), SIF_RANGE | SIF_PAGE | SIF_POS, 0, scrollRange_.totalRows() - 1, static_cast<UINT>(pageRows), top_, 0};
        if (tailPreview()) {
            const auto viewportBytes = scaleFileBytes(pageRows, std::max(1, rows), document_->tailEndOffset - document_->tailOffset);
            const FileByteScroll range{document_->fileBytes, viewportBytes};
            const auto byte = pendingFileOffset_.value_or(!tailPaused() ? document_->fileBytes : fileRowByte(top_));
            vertical.nMax = range.range() - 1; vertical.nPage = static_cast<UINT>(range.page()); vertical.nPos = range.position(byte);
        }
        SetScrollInfo(window_, SB_VERT, &vertical, FALSE);
        SCROLLINFO horizontal{sizeof(horizontal), SIF_RANGE | SIF_PAGE | SIF_POS, 0, wrapping() ? 0 : cols - 1, static_cast<UINT>(pageCols), left_, 0}; SetScrollInfo(window_, SB_HORZ, &horizontal, FALSE);
    }
    tailWasPaused_ = tailPaused();
}
void Viewer::scrollTable(int vertical) {
    const bool wasPaused = tailWasPaused_;
    revealFind_ = false;
    if (tailPreview() && loadsWindows() && vertical) {
        if (pendingFileOffset_) {
            pendingFileRows_ = static_cast<int>(std::clamp<int64_t>(static_cast<int64_t>(pendingFileRows_) + vertical, -1000000, 1000000));
            scrollbars(); UpdateWindow(window_); return;
        }
        // An unparsable window has no rows; step past it by bytes instead.
        if (!csv_.valid()) {
            if (vertical < 0 && document_->tailOffset > bomBytes()) requestFileWindow(document_->tailOffset - 1);
            else if (vertical > 0 && document_->tailEndOffset < document_->fileBytes) requestFileWindow(document_->tailEndOffset);
            UpdateWindow(window_); return;
        }
        const auto next = static_cast<int64_t>(csv_.top()) + vertical;
        const bool before = next < 0 && document_->tailOffset > bomBytes();
        const bool after = vertical > 0 && next + csv_.page() >= static_cast<int64_t>(csv_.rows()) && document_->tailEndOffset < document_->fileBytes;
        if (before || after) {
            // Anchor on the top record; the byte before it lies in the
            // preceding record, so a backward read includes that record.
            const auto anchor = fileByteAt(csv_.rowOffset(static_cast<size_t>(csv_.top())));
            requestFileWindow(before ? anchor - 1 : anchor, before ? vertical + 1 : vertical);
            UpdateWindow(window_); return;
        }
    }
    csv_.scrollTo(csv_.top() + vertical); scrollbars();
    if (wasPaused && tailPreview() && !tailPaused() && tailRequested) tailRequested();
    UpdateWindow(window_);
}
bool Viewer::moveTableCaret(int64_t rows, bool extend) {
    if (!tailPreview() || !loadsWindows() || !csv_.valid()) return false;
    if (pendingFileOffset_) {
        // Keep moving relative to an outstanding caret move. A pending scroll
        // or seek decides the next window, so further moves wait for it.
        if (csvCarry_ && csvCarry_->move && rows != std::numeric_limits<int64_t>::min() && rows != std::numeric_limits<int64_t>::max())
            pendingFileRows_ = static_cast<int>(std::clamp<int64_t>(static_cast<int64_t>(pendingFileRows_) + rows, -1000000, 1000000));
        return true;
    }
    const bool backwards = rows < 0;
    // A caret outside the window always reads its own record's window.
    if (!csv_.caretSide() && (backwards ? document_->tailOffset <= bomBytes() : document_->tailEndOffset >= document_->fileBytes)) return false;
    auto carry = captureCsv(); carry.move = true; carry.extend = extend;
    const auto record = carry.record;
    if (rows == std::numeric_limits<int64_t>::min()) requestFileWindow(0, 0, carry);
    else if (rows == std::numeric_limits<int64_t>::max()) requestFileWindow(std::numeric_limits<uint64_t>::max(), 0, carry);
    else if (backwards) requestFileWindow(record - std::min<uint64_t>(record, 1), static_cast<int>(std::max<int64_t>(rows + 1, -1000000)), carry);
    else requestFileWindow(record, static_cast<int>(std::min<int64_t>(rows, 1000000)), carry);
    UpdateWindow(window_);
    return true;
}
void Viewer::loadTableRows(int direction) {
    // Runs while the table paints a drag frame, so it never repaints itself.
    // A window already on its way carries the drag on once it arrives.
    if (!tailPreview() || !loadsWindows() || pendingFileOffset_ || !csv_.valid()) return;
    if (direction < 0 ? document_->tailOffset <= bomBytes() : document_->tailEndOffset >= document_->fileBytes) return;
    // Read around the top record as scrolling does, but leave it in place:
    // the drag scrolls on through the arriving rows at its own pace.
    const auto top = fileByteAt(csv_.rowOffset(static_cast<size_t>(csv_.top())));
    requestFileWindow(direction < 0 ? top - 1 : top, direction < 0 ? 1 : 0);
}
void Viewer::scroll(int vertical, int horizontal) {
    if (csv_.active()) { scrollTable(vertical); return; }
    const bool wasPaused = tailWasPaused_;
    revealFind_ = false;
    if (tailPreview() && loadsWindows() && vertical) {
        if (pendingFileOffset_) {
            pendingFileRows_ = static_cast<int>(std::clamp<int64_t>(static_cast<int64_t>(pendingFileRows_) + vertical, -1000000, 1000000));
            left_ += horizontal; scrollbars(); InvalidateRect(window_, nullptr, FALSE); UpdateWindow(window_); return;
        }
        const auto next = static_cast<int64_t>(top_) + vertical;
        const bool before = next < 0 && document_->tailOffset > (document_->encoding.compare(0, 6, "UTF-16") == 0 ? 2u : 3u);
        const bool after = vertical > 0 && next + visibleRows() >= static_cast<int64_t>(rowCount()) && document_->tailEndOffset < document_->fileBytes;
        if (before || after) {
            // Keep an existing row as the anchor. After the larger window
            // arrives, apply the original line/page movement to that row.
            const auto lastLine = document_->line(document_->lines.size() - 1);
            const bool clipped = after && (wrapping() ? textLayout_.row(*document_, rowCount() - 1).end < lastLine.size() : lastLine.size() > maxLineColumns);
            // A line can exceed the display column limit and the byte cache.
            // Seeking at its displayed prefix would reload the same fragment.
            // Finish scrolling through its visible prefix before advancing.
            if (!clipped || next >= static_cast<int64_t>(rowCount())) {
                const auto anchor = fileRowByte(top_);
                // Include the preceding row in a backward read. A giant
                // preceding line would otherwise be discarded as a partial
                // first line, leaving this window unchanged forever.
                requestFileWindow(before ? anchor - 1 : clipped ? document_->tailEndOffset : anchor,
                    before ? vertical + 1 : clipped ? 0 : vertical);
                UpdateWindow(window_); return;
            }
        }
    }
    top_ += vertical; left_ += horizontal; scrollbars(); caretPosition();
    InvalidateRect(window_, nullptr, FALSE);
    // Refresh on returning to EOF even if no further filesystem event arrives.
    if (wasPaused && tailPreview() && !tailPaused() && tailRequested) tailRequested();
    // WM_PAINT has lower priority than mouse input. Present this position
    // before handling another move, including while a thumb is dragged quickly.
    UpdateWindow(window_);
}
void Viewer::extendSelection(int x, int y) {
    selectionPoint_ = {x, y};
    const auto rect = contentRect();
    const int top = contentTop() + stickyRows() * cellHeight_;
    if (rect.bottom <= top) return;
    if (columnDragging_) { extendColumns(x, std::clamp(y, top, static_cast<int>(rect.bottom) - 1)); return; }
    // Hit-test the visible edge; the timer brings further rows into view.
    caret_ = position(x, std::clamp(y, top, static_cast<int>(rect.bottom) - 1), &caretTrailing_);
    caretPosition(); InvalidateRect(window_, nullptr, FALSE); UpdateWindow(window_);
}
void Viewer::clearColumns() {
    if (!columnRanges_.empty()) anchor_ = caret_;
    columnRanges_.clear();
}
void Viewer::syncColumns() {
    if (columnRanges_.empty()) return;
    columnActive_ = std::min(columnActive_, columnRanges_.size() - 1);
    const auto& range = columnRanges_[columnActive_];
    anchor_ = caret_ = columnCaretAtEnd_ ? range.end : range.begin;
    caretTrailing_ = columnCaretAtEnd_ && range.trailing;
}
bool Viewer::hasSelection() const {
    return columnRanges_.empty() ? anchor_ != caret_ : std::any_of(columnRanges_.begin(), columnRanges_.end(),
        [](const ColumnRange& range) { return range.begin != range.end || range.virtualWidth; });
}
void Viewer::extendColumns(int x, int y) {
    const size_t lastRow = std::min(rowCount() - 1, static_cast<size_t>(std::max(0, (y - contentTop()) / cellHeight_ + top_)));
    const int origin = textGutter() + (splitDiff() && after_ ? contentRect().right / 2 + 1 : 0);
    if (splitDiff()) x = std::min(x, static_cast<int>(after_ ? contentRect().right : contentRect().right / 2));
    const int column = std::clamp((x - origin + cellWidth_ / 2) / cellWidth_ + left_, 0, static_cast<int>(maxLineColumns));
    columnRanges_.clear();
    for (size_t row = std::min(columnStartRow_, lastRow); row <= std::max(columnStartRow_, lastRow); ++row) {
        WrappedRow wrapped;
        std::string_view line; size_t offset = 0;
        if (diff_) {
            const auto change = diff_->displayRow(diffRow(row), inlineView_);
            const auto source = after_ ? change.after : change.before;
            if (change.heading || !source.number) continue;
            line = diff_->line(source); offset = diff_->offset(source);
            if (wrapping()) {
                if (diffLayout_.row(row).continuation >= wrappedLineRows(line, diffLayout_.columns())) continue;
                wrapped = diffLayout_.textRow(*diff_, row, after_);
            }
        } else {
            if (wrapping()) wrapped = textLayout_.row(*document_, row);
            const size_t logical = wrapping() ? wrapped.line : row;
            line = document_->line(logical); offset = document_->lines[logical];
        }
        if (!wrapping()) wrapped.end = line.size();
        auto range = columnRange(line, wrapped, columnStart_, column);
        range.begin += offset; range.end += offset;
        columnRanges_.push_back(range);
    }
    columnActive_ = lastRow < columnStartRow_ || columnRanges_.empty() ? 0 : columnRanges_.size() - 1;
    columnCaretAtEnd_ = column >= columnStart_;
    syncColumns(); caretPosition(); InvalidateRect(window_, nullptr, FALSE); UpdateWindow(window_);
}
void Viewer::scrollSelection() {
    if (!selecting_ || GetCapture() != window_) { stopSelection(); return; }
    const auto rect = contentRect();
    const int rows = selectionScrollRows(selectionPoint_.y, contentTop() + stickyRows() * cellHeight_, rect.bottom, cellHeight_);
    if (!rows) return;
    const int previous = top_;
    top_ += rows; scrollbars();
    if (top_ != previous) extendSelection(selectionPoint_.x, selectionPoint_.y);
}
void Viewer::stopSelection() {
    if (window_) KillTimer(window_, selectionTimer);
    if (!selecting_) return;
    selecting_ = false; columnDragging_ = false;
    if (GetCapture() == window_) ReleaseCapture();
}
size_t Viewer::position(int x, int y, bool* trailing, WordRange* word) const {
    if (trailing) *trailing = false;
    if (!document_ || !rowCount()) return 0;
    if (const int sticky = stickyRows()) y = std::max(y, contentTop() + sticky * cellHeight_);
    const size_t visualRow = std::min(rowCount() - 1, static_cast<size_t>(std::max(0, (y - contentTop()) / cellHeight_ + top_)));
    int origin = textGutter();
    WrappedRow wrapped;
    std::string_view line; size_t offset = 0;
    if (diff_) {
        const size_t row = diffRow(visualRow);
        const auto rect = contentRect();
        if (splitDiff()) {
            origin += after_ ? static_cast<int>(rect.right) / 2 + 1 : 0;
            x = std::min(x, static_cast<int>(after_ ? rect.right : rect.right / 2));
        }
        auto change = diff_->displayRow(row, inlineView_);
        const bool after = inlineView_ && !(edit_ && after_) ? change.after.number != 0 : after_;
        auto source = after ? change.after : change.before;
        if (!source.number) {
            // Empty alignment cells map to the next source line's start, or
            // the preceding line's end when this side has no more content.
            for (size_t next = row + 1; next < diff_->rowCount(inlineView_); ++next) {
                change = diff_->displayRow(next, inlineView_); source = after_ ? change.after : change.before;
                if (source.number) return diff_->offset(source);
            }
            for (size_t previous = row; previous > 0; --previous) {
                change = diff_->displayRow(previous - 1, inlineView_); source = after_ ? change.after : change.before;
                if (source.number) return diff_->offset(source) + diff_->line(source).size();
            }
            return 0;
        }
        line = diff_->line(source); offset = diff_->offset(source);
        if (wrapping()) wrapped = diffLayout_.textRow(*diff_, visualRow, after);
    } else {
        if (wrapping()) wrapped = textLayout_.row(*document_, visualRow);
        const size_t logicalRow = wrapping() ? wrapped.line : visualRow;
        line = document_->line(logicalRow); offset = document_->lines[logicalRow];
    }
    // A double-click targets the character under the pointer, including its
    // right half, rather than rounding to the nearest insertion point.
    const int target = std::max(0, (x - origin + (word ? 0 : cellWidth_ / 2)) / cellWidth_ + left_) + (wrapping() ? wrapped.column : 0);
    int col = wrapping() ? wrapped.column : 0; size_t p = wrapping() ? wrapped.begin : 0;
    const size_t end = wrapping() ? wrapped.end : line.size();
    while (p < end && col < target) {
        const size_t before = p; const char32_t c = decodeUtf8(line, p);
        const int width = c == '\t' ? 4 - col % 4 : std::max(1, cellWidth(c));
        if (col + width > target) { p = before; break; } col += width;
    }
    if (word) {
        const auto range = p < end ? wordRange(line, p) : WordRange{p, p};
        *word = {offset + range.begin, offset + range.end};
    }
    if (trailing && wrapping()) *trailing = p == wrapped.end && p < line.size();
    return offset + p;
}
void Viewer::copy() {
    if (!document_ || !hasSelection()) return;
    if (!columnRanges_.empty()) {
        const auto text = selectedColumns(document_->text, columnRanges_);
        if (!text || !copyText(window_, wide(*text))) MessageBeep(MB_ICONWARNING);
        return;
    }
    const size_t start = std::min(anchor_, caret_), end = std::max(anchor_, caret_);
    size_t anchor = 0, caret = 0;
    if (diff_ && editSelection(anchor, caret)) copyText(window_, wide(std::string_view(edit_->document.text).substr(std::min(anchor, caret), std::max(anchor, caret) - std::min(anchor, caret))));
    else if (diff_) copyText(window_, wide(diff_->selectedText(after_, start, end, inlineView_)));
    else copyText(window_, wide(std::string_view(document_->text).substr(start, end - start)));
}
void Viewer::cut() {
    if (!columnRanges_.empty()) {
        size_t anchor = 0, caret = 0;
        if (!editSelection(anchor, caret) || !hasSelection()) return;
        const auto text = selectedColumns(document_->text, columnRanges_);
        if (text && copyText(window_, wide(*text))) replaceColumnSelection("");
        else MessageBeep(MB_ICONWARNING);
        return;
    }
    size_t anchor = 0, caret = 0;
    if (!editSelection(anchor, caret)) return;
    const auto range = edit_->cutRange(anchor, caret);
    if (range.begin == range.end) return;
    if (!copyText(window_, wide(range.text)) || !edit_->replace(range.begin, range.end, "")) { MessageBeep(MB_ICONWARNING); return; }
    anchor_ = caret_ = range.begin; edited();
}
void Viewer::findLayout() {
    if (findBar_.window()) findBar_.layout(0, Scrollbars::contentRect(window_).right, header_);
}
std::optional<std::wstring> Viewer::searchSeed() const {
    if (csv_.active()) return csv_.searchSeed();
    if (csvDiff_.active()) return {};
    if (!document_ || html_.active() || !columnRanges_.empty() || anchor_ == caret_) return {};
    const size_t begin = std::min(anchor_, caret_), end = std::max(anchor_, caret_);
    if (end - begin > 2048) return {};
    const auto selected = diff_ ? diff_->selectedText(after_, begin, end, inlineView_) : document_->text.substr(begin, end - begin);
    if (selected.empty() || selected.find_first_of("\r\n") != std::string::npos) return {};
    return wide(selected);
}
void Viewer::find() {
    if (!document_) return;
    // In a table the current cell always holds a value; reusing it after
    // navigating to a match would replace the query with the whole cell.
    const auto seed = csv_.active() && findBar_.visible() ? std::nullopt : searchSeed();
    stopSelection(); clearColumns();
    if (html_.active()) setHtmlPreview(false);
    // Search runs over the patch text, which the Split / Inline view shows.
    if (csvDiff_.active()) setCsvDiffTable(false);
    findBar_.show(seed); scrollbars(); findLayout(); requestFind();
    InvalidateRect(window_, nullptr, FALSE);
}
void Viewer::findNext(bool backwards) {
    if (!document_) return;
    if (!findBar_.visible()) find();
    requestFind(true, backwards);
}
bool Viewer::findKey(const MSG& message) {
    if (html_.active()) return false;
    if (csv_.active() && csv_.composing() && message.hwnd == window_) return false;
    if (ime_.active() && message.hwnd == window_) return false;
    if (message.message != WM_KEYDOWN || !document_) return false;
    const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0, shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
    if (ctrl && !shift && !(GetKeyState(VK_MENU) & 0x8000) && message.wParam == 'F') { find(); return true; }
    if (message.hwnd == findBar_.window()) return false; // Let the input's IME handle these keys first.
    if (!ctrl && message.wParam == VK_F3) { findNext(shift); return true; }
    // Escape cancels a cell edit before it closes the find bar.
    if (message.wParam == VK_ESCAPE && findBar_.visible() && !(csv_.active() && csv_.editing() && message.hwnd == window_)) { findBar_.close(); return true; }
    return false;
}
void Viewer::requestFind(bool navigate, bool backwards, bool reveal) {
    KillTimer(window_, findTimer);
    if (!findBar_.visible() || !document_) return;
    revealFind_ = reveal; findStarted_ = std::chrono::steady_clock::now();
    if (csv_.active()) {
        csv_.find(utf8(findBar_.query()), findBar_.matchCase(), navigate, backwards);
        if (csv_.search().ready()) findBar_.status(L"");
        else SetTimer(window_, findTimer, navigate ? 1 : 60, nullptr);
        return;
    }
    size_t origin = std::min(anchor_, caret_);
    if (navigate) origin = backwards ? std::min(anchor_, caret_) : std::max(anchor_, caret_);
    search_.query(utf8(findBar_.query()), findBar_.matchCase());
    search_.start(origin, backwards);
    if (search_.ready()) findBar_.status(L"");
    else SetTimer(window_, findTimer, navigate ? 1 : 60, nullptr);
    InvalidateRect(window_, nullptr, FALSE);
}
void Viewer::searchSlice() {
    if (!findBar_.visible() || !document_ || (csv_.active() ? csv_.search().ready() : search_.ready())) { KillTimer(window_, findTimer); return; }
    // Search the live document on the UI thread in short, cancellable slices.
    // An edit or tab change replaces this state before another slice can run.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2);
    if (csv_.active()) {
        do {
            if (csv_.findStep(1024)) {
                KillTimer(window_, findTimer);
                const auto& found = csv_.search();
                findBar_.status(!found.count() ? L"No results" : revealFind_ ? std::to_wstring(found.ordinal()) + L" / " + std::to_wstring(found.count()) + L" cells" : std::to_wstring(found.count()) + L" cells");
                if (revealFind_) csv_.revealFind();
                else InvalidateRect(window_, nullptr, FALSE);
                return;
            }
        } while (std::chrono::steady_clock::now() < deadline);
        searchingStatus(); SetTimer(window_, findTimer, 1, nullptr);
        return;
    }
    const std::function<bool(TextMatch)> accept = diff_ ? std::function<bool(TextMatch)>([this](TextMatch match) { return diff_->inlineRowForText(match.begin, match.end).has_value(); }) : std::function<bool(TextMatch)>{};
    do {
        if (search_.step(document_->text, 8192, accept)) {
            KillTimer(window_, findTimer);
            findBar_.status(!search_.count() ? L"No results" : revealFind_ ? std::to_wstring(search_.ordinal()) + L" / " + std::to_wstring(search_.count()) : std::to_wstring(search_.count()) + L" matches");
            if (revealFind_) revealMatch();
            else InvalidateRect(window_, nullptr, FALSE);
            return;
        }
    } while (std::chrono::steady_clock::now() < deadline);
    searchingStatus(); SetTimer(window_, findTimer, 1, nullptr);
}
void Viewer::searchingStatus() {
    if (std::chrono::steady_clock::now() - findStarted_ >= std::chrono::seconds(1)) findBar_.status(L"Searching…");
}
void Viewer::revealMatch() {
    if (!search_.current()) { InvalidateRect(window_, nullptr, FALSE); return; }
    revealRange(*search_.current());
}
bool Viewer::selectSearch(size_t begin, size_t end, const std::string& query, bool matchCase, bool regex) {
    if (!document_ || diff_ || begin >= end || end > document_->text.size()) return false;
    if (regex) {
        // The match must still be found at the same place within its line.
        RegexPattern pattern; if (!pattern.assign(query, matchCase).empty()) return false;
        const auto& lines = document_->lines;
        const auto row = static_cast<size_t>(std::upper_bound(lines.begin(), lines.end(), begin) - lines.begin() - 1);
        const size_t start = lines[row];
        auto line = std::string_view(document_->text).substr(start, (row + 1 < lines.size() ? lines[row + 1] : document_->text.size()) - start);
        if (!line.empty() && line.back() == '\n') line.remove_suffix(1);
        bool found = false;
        pattern.line(line, [&](const RegexMatch& match) { found = start + match.begin == begin && start + match.end == end; return !found && start + match.begin <= begin; });
        if (!found) return false;
    } else {
        LiteralPattern pattern; pattern.assign(query, matchCase); TextSearchCursor cursor;
        const auto text = std::string_view(document_->text).substr(begin, end - begin);
        const auto match = pattern.next(text, cursor, text.size());
        if (!match || match->begin != 0 || match->end != text.size()) return false;
    }
    if (html_.active()) setHtmlPreview(false);
    if (csv_.active()) setCsvTable(false);
    revealFind_ = false; revealRange({begin, end}); return true;
}
int Viewer::stickyPush(const DiffFile* file) const {
    const int rows = stickyRows(file);
    for (int screenRow = 1; screenRow < rows; ++screenRow) {
        const size_t row = static_cast<size_t>(top_ + screenRow);
        if (row >= rowCount()) break;
        if (diff_->fileForRow(diffRow(row), inlineView_) != file) return rows - screenRow;
    }
    return 0;
}
void Viewer::revealRange(TextMatch match) {
    stopSelection(); clearColumns();
    anchor_ = match.begin; caret_ = match.end; caretTrailing_ = false;
    const size_t patchRow = static_cast<size_t>(std::upper_bound(document_->lines.begin(), document_->lines.end(), match.begin) - document_->lines.begin() - 1);
    auto line = document_->line(patchRow); size_t offset = document_->lines[patchRow], row = patchRow;
    const int origin = textGutter();
    if (diff_) {
        const auto inlineRow = diff_->inlineRowForText(match.begin, match.end); if (!inlineRow) return;
        const auto change = diff_->displayRow(*inlineRow, true);
        after_ = change.after.number != 0;
        const auto source = after_ ? change.after : change.before;
        row = diff_->rowForLine(source, after_, inlineView_); line = diff_->line(source); offset = diff_->offset(source);
    }
    if (wrapping()) row = diff_ ? diffLayout_.rowForOffset(*diff_, row, match.begin - offset, after_) : textLayout_.rowForOffset(*document_, match.begin);
    if (static_cast<int>(row) < top_ + stickyRows() || static_cast<int>(row) >= top_ + visibleRows())
        top_ = std::max(0, static_cast<int>(row) - std::max(1, visibleRows() / 2));
    if (!wrapping()) {
        int column = 0;
        for (size_t p = 0; p < line.size() && offset + p < match.begin;) { const auto ch = decodeUtf8(line, p); column += ch == '\t' ? 4 - column % 4 : std::max(1, cellWidth(ch)); }
        const int width = contentRect().right / (splitDiff() ? 2 : 1);
        const int columns = std::max(1, (width - origin) / cellWidth_);
        if (column < left_ || column >= left_ + columns) left_ = std::max(0, column - columns / 3);
    }
    scrollbars(); caretPosition(); InvalidateRect(window_, nullptr, FALSE);
}
POINT Viewer::caretPoint() const {
    auto point = caretPoint(caret_, caretTrailing_);
    if (!columnRanges_.empty()) {
        const auto& range = columnRanges_[columnActive_];
        point.x += (range.padding + (columnCaretAtEnd_ ? range.virtualWidth : 0)) * cellWidth_;
    }
    return point;
}
POINT Viewer::caretPoint(size_t caret, bool trailing) const {
    if (!document_) return {gutter_, contentTop()};
    const auto& d = *document_;
    if (diff_) {
        const size_t patchRow = static_cast<size_t>(std::upper_bound(document_->lines.begin(), document_->lines.end(), caret) - document_->lines.begin() - 1);
        const DiffLine source{static_cast<uint32_t>(patchRow), 1};
        size_t row = diff_->rowForLine(source, after_, inlineView_);
        const auto line = diff_->line(source); const auto offset = diff_->offset(source);
        if (wrapping()) row = diffLayout_.rowForOffset(*diff_, row, caret - offset, after_, trailing);
        const auto wrapped = wrapping() ? diffLayout_.textRow(*diff_, row, after_) : WrappedRow{};
        int column = wrapping() ? wrapped.column : 0;
        for (size_t p = wrapping() ? wrapped.begin : 0; p < line.size() && offset + p < caret;) {
            const auto c = decodeUtf8(line, p); column += c == '\t' ? 4 - column % 4 : std::max(1, cellWidth(c));
        }
        if (wrapping()) column -= wrapped.column;
        const int origin = textGutter() + (splitDiff() && after_ ? contentRect().right / 2 + 1 : 0);
        return {origin + (column - left_) * cellWidth_, contentTop() + (static_cast<int>(row) - top_) * cellHeight_};
    }
    const size_t row = wrapping() ? textLayout_.rowForOffset(d, caret, trailing) : static_cast<size_t>(std::upper_bound(d.lines.begin(), d.lines.end(), caret) - d.lines.begin() - 1);
    const auto wrapped = wrapping() ? textLayout_.row(d, row) : WrappedRow{};
    const size_t logicalRow = wrapping() ? wrapped.line : row;
    const auto line = d.line(logicalRow); int col = wrapping() ? wrapped.column : 0;
    for (size_t p = wrapping() ? wrapped.begin : 0; p < line.size() && d.lines[logicalRow] + p < caret;) { const auto c = decodeUtf8(line, p); col += c == '\t' ? 4 - col % 4 : std::max(1, cellWidth(c)); }
    if (wrapping()) col -= wrapped.column;
    return {gutter_ + (col - left_) * cellWidth_, contentTop() + (static_cast<int>(row) - top_) * cellHeight_};
}
RECT Viewer::inputRect() const {
    const auto rect = contentRect();
    return {textGutter() + (splitDiff() ? rect.right / 2 + 1 : 0), contentTop() + stickyRows() * cellHeight_, rect.right, rect.bottom};
}
void Viewer::caretPosition(bool reveal) {
    if (csv_.active()) return;
    if (csvDiff_.active()) { KillTimer(window_, caretTimer); caretVisible_ = false; if (GetFocus() == window_) DestroyCaret(); return; }
    size_t anchor = 0, caret = 0;
    if (!editSelection(anchor, caret)) {
        KillTimer(window_, caretTimer); caretVisible_ = false;
        if (GetFocus() == window_) DestroyCaret();
        return;
    }
    auto point = caretPoint();
    if (reveal) {
        const auto r = contentRect();
        const int top = contentTop() + stickyRows() * cellHeight_;
        const int origin = textGutter() + (splitDiff() ? r.right / 2 + 1 : 0);
        if (point.y < top) top_ -= (top - point.y + cellHeight_ - 1) / cellHeight_;
        else if (point.y + cellHeight_ > r.bottom) top_ += (point.y + cellHeight_ - r.bottom + cellHeight_ - 1) / cellHeight_;
        if (!wrapping()) {
            if (point.x < origin) left_ -= (origin - point.x + cellWidth_ - 1) / cellWidth_;
            else if (point.x + cellWidth_ > r.right) left_ += (point.x + cellWidth_ - r.right + cellWidth_ - 1) / cellWidth_;
        }
        scrollbars(); point = caretPoint();
    }
    if (GetFocus() == window_) {
        positionIme(window_, renderer_.compositionCaret(ime_.text(), point, cellWidth_, cellHeight_, inputRect()), cellHeight_, renderer_.compositionFont());
        caretVisible_ = true; KillTimer(window_, caretTimer);
        const UINT blink = GetCaretBlinkTime();
        if (blink != INFINITE) SetTimer(window_, caretTimer, blink ? blink : 500, nullptr);
        InvalidateRect(window_, nullptr, FALSE);
    }
}
bool Viewer::editSelection(size_t& anchor, size_t& caret) const {
    if (!edit_ || html_.active() || csv_.active() || csvDiff_.active()) return false;
    if (!diff_) { anchor = anchor_; caret = caret_; return true; }
    // Only the removed side is shown, so there is no working line to edit.
    if (!after_ || diffOptions_.side == DiffSide::Before) return false;
    const auto first = diff_->workingOffset(anchor_), last = diff_->workingOffset(caret_);
    if (!first || !last) return false;
    anchor = *first; caret = *last; return true;
}
void Viewer::edited() {
    windowEdited();
    if (diff_) {
        presentDiff(std::make_shared<DiffDocument>(workingDiff(*diffBefore_, edit_->document)));
        anchor_ = diff_->patchOffset(anchor_); caret_ = diff_->patchOffset(caret_); after_ = true;
        for (auto& range : columnRanges_) { range.begin = diff_->patchOffset(range.begin); range.end = diff_->patchOffset(range.end); }
    }
    updateGitLines();
    layoutDirty_ = true; caretTrailing_ = false; requestFind(false, false, false); scrollbars(); caretPosition(true); InvalidateRect(window_, nullptr, FALSE); if (changed) changed(); if (statusChanged) statusChanged();
}
void Viewer::undo(bool redo) {
    stopSelection(); clearColumns();
    size_t anchor = 0, caret = 0;
    if (!editSelection(anchor, caret)) return;
    if (redo ? edit_->redo(anchor, caret) : edit_->undo(anchor, caret)) { anchor_ = anchor; caret_ = caret; edited(); }
}
void Viewer::selectAll() {
    if (!document_) return;
    stopSelection(); clearColumns();
    anchor_ = 0; caret_ = document_->text.size();
    if (diff_ && edit_) { anchor_ = diff_->patchOffset(0); caret_ = diff_->patchOffset(edit_->document.text.size()); after_ = true; }
    caretPosition(); InvalidateRect(window_, nullptr, FALSE);
}
void Viewer::replaceColumnSelection(std::string_view text, bool paste, ColumnErase erase) {
    size_t anchor = 0, caret = 0;
    if (!editSelection(anchor, caret)) return;
    stopSelection();
    auto ranges = columnRanges_;
    if (diff_) for (auto& range : ranges) {
        const auto begin = diff_->workingOffset(range.begin), end = diff_->workingOffset(range.end);
        if (!begin || !end) return;
        range.begin = *begin; range.end = *end;
    }
    if (!replaceColumns(*edit_, ranges, text, paste, erase)) { MessageBeep(MB_ICONWARNING); return; }
    columnRanges_ = std::move(ranges); columnCaretAtEnd_ = true;
    syncColumns(); edited();
}
void Viewer::replace(std::string text, bool paste) {
    size_t anchor = 0, caret = 0;
    if (!editSelection(anchor, caret)) return;
    std::string normalized; const auto newline = edit_->newline();
    for (size_t p = 0; p < text.size(); ++p) {
        if (text[p] == '\r' || text[p] == '\n') { if (text[p] == '\r' && p + 1 < text.size() && text[p + 1] == '\n') ++p; normalized += newline; }
        else normalized += text[p];
    }
    if (!columnRanges_.empty()) { replaceColumnSelection(normalized, paste); return; }
    const size_t begin = std::min(anchor, caret), end = std::max(anchor, caret), length = normalized.size();
    if (edit_->replace(begin, end, std::move(normalized))) { anchor_ = caret_ = begin + length; edited(); }
    else MessageBeep(MB_ICONWARNING);
}
void Viewer::outdent() {
    size_t anchor = 0, caret = 0;
    if (!editSelection(anchor, caret)) return;
    stopSelection();
    auto ranges = columnRanges_;
    if (ranges.empty()) ranges.push_back({std::min(anchor, caret), std::max(anchor, caret)});
    else if (diff_) for (auto& range : ranges) {
        const auto begin = diff_->workingOffset(range.begin), end = diff_->workingOffset(range.end);
        if (!begin || !end) return;
        range.begin = *begin; range.end = *end;
    }
    const auto revision = edit_->revision;
    if (!outdentLines(*edit_, ranges)) { MessageBeep(MB_ICONWARNING); return; }
    if (edit_->revision == revision) return;
    if (columnRanges_.empty()) {
        anchor_ = anchor <= caret ? ranges.front().begin : ranges.front().end;
        caret_ = anchor <= caret ? ranges.front().end : ranges.front().begin;
    } else {
        columnRanges_ = std::move(ranges); syncColumns();
    }
    edited();
}
void Viewer::moveCaret(WPARAM key, bool shift, bool ctrl) {
    stopSelection(); clearColumns();
    revealFind_ = false;
    size_t anchor = 0, caret = 0;
    if (!editSelection(anchor, caret)) return;
    const auto& d = edit_->document;
    const size_t row = static_cast<size_t>(std::upper_bound(d.lines.begin(), d.lines.end(), caret) - d.lines.begin() - 1);
    size_t visualRow = wrapping() && !diff_ ? textLayout_.rowForOffset(d, caret, caretTrailing_) : row;
    if (diff_) {
        const size_t patchRow = static_cast<size_t>(std::upper_bound(document_->lines.begin(), document_->lines.end(), caret_) - document_->lines.begin() - 1);
        visualRow = diff_->rowForLine(DiffLine{static_cast<uint32_t>(patchRow), 1}, true, inlineView_);
        if (wrapping()) visualRow = diffLayout_.rowForOffset(*diff_, visualRow, caret - d.lines[row], true, caretTrailing_);
    }
    const auto wrapped = !wrapping() ? WrappedRow{} : diff_ ? diffLayout_.textRow(*diff_, visualRow, true) : textLayout_.row(d, visualRow);
    const auto point = caretPoint();
    caretTrailing_ = false;
    size_t next = caret;
    if (key == VK_LEFT) next = !shift && anchor != caret ? std::min(anchor, caret) : ctrl ? edit_->previousWord(caret) : edit_->previous(caret);
    else if (key == VK_RIGHT) next = !shift && anchor != caret ? std::max(anchor, caret) : ctrl ? edit_->nextWord(caret) : edit_->next(caret);
    else if (key == VK_HOME) next = ctrl ? 0 : d.lines[row] + (wrapping() ? wrapped.begin : 0);
    else if (key == VK_END) {
        next = ctrl ? d.text.size() : d.lines[row] + (wrapping() ? wrapped.end : d.line(row).size());
        caretTrailing_ = wrapping() && !ctrl && wrapped.end < d.line(row).size();
    }
    else {
        const int delta = key == VK_UP ? -1 : key == VK_DOWN ? 1 : key == VK_PRIOR ? -visibleRows() : visibleRows();
        const auto target = static_cast<size_t>(std::clamp<int>(static_cast<int>(visualRow) + delta, 0, static_cast<int>(rowCount()) - 1));
        // With no row above (or below), move to the start (or end) of the
        // document so Shift+Up on the first row still extends the selection.
        if (!diff_ && delta < 0 && visualRow == 0) next = 0;
        else if (!diff_ && delta > 0 && visualRow + 1 >= rowCount()) next = d.text.size();
        else if (diff_) {
            for (int at = static_cast<int>(target); at >= 0 && at < static_cast<int>(rowCount()); at += delta < 0 ? -1 : 1) {
                const auto change = diff_->displayRow(diffRow(static_cast<size_t>(at)), inlineView_);
                if (!change.after.number) continue;
                const auto offset = position(point.x, contentTop() + (at - top_) * cellHeight_, &caretTrailing_);
                if (const auto file = diff_->workingOffset(offset)) { next = *file; break; }
            }
        } else next = position(point.x, contentTop() + (static_cast<int>(target) - top_) * cellHeight_, &caretTrailing_);
    }
    caret_ = diff_ ? shownCaret(diff_->patchOffset(next), key == VK_RIGHT || key == VK_END || key == VK_DOWN || key == VK_NEXT) : next;
    if (!shift) anchor_ = caret_;
    caretPosition(true); InvalidateRect(window_, nullptr, FALSE);
}
size_t Viewer::shownCaret(size_t offset, bool forward) const {
    if (!diff_ || diff_ == diffSource_ || document_->lines.empty()) return offset;
    const auto& d = *diff_;
    const size_t patchRow = static_cast<size_t>(std::upper_bound(document_->lines.begin(), document_->lines.end(), offset) - document_->lines.begin() - 1);
    const size_t count = d.rowCount(true);
    size_t index = inlineRowAtPatch(d, patchRow);
    if (index < count) {
        const auto row = d.displayRow(index, true);
        if (row.after.number && row.after.row == patchRow) return offset;
    }
    const auto start = [&](size_t i) { const auto row = d.displayRow(i, true); return row.after.number ? std::optional<size_t>(d.offset(row.after)) : std::nullopt; };
    const auto end = [&](size_t i) { const auto row = d.displayRow(i, true); return row.after.number ? std::optional<size_t>(d.offset(row.after) + d.line(row.after).size()) : std::nullopt; };
    for (int pass = 0; pass < 2; ++pass, forward = !forward) {
        if (forward) { for (size_t i = index; i < count; ++i) if (const auto at = start(i)) return *at; }
        else for (size_t i = std::min(index, count); i-- > 0;) if (const auto at = end(i)) return *at;
    }
    return offset;
}
void Viewer::paintGitMarks() {
    if (!document_ || html_.active()) return;
    const auto r = Scrollbars::contentRect(window_);
    const int left = contentRect().right;
    renderer_.fill({left, 0, r.right, r.bottom}, background);
    auto track = Scrollbars::trackRect(window_, SB_VERT);
    if (!(GetWindowLongPtrW(window_, GWL_STYLE) & WS_VSCROLL)) track = {left, contentTop(), r.right, r.bottom};
    const size_t rows = static_cast<size_t>(std::max(scrollRange_.totalRows(), visibleRows()));
    const auto thumb = Scrollbars::thumbRect(window_, SB_VERT);
    // Exclude the row covered by a sticky filename; include a partial bottom
    // row because its change background is still visible in the editor.
    const size_t first = static_cast<size_t>(top_ + stickyRows());
    const size_t last = static_cast<size_t>(top_ + std::max(0, (static_cast<int>(r.bottom) - contentTop() + cellHeight_ - 1) / cellHeight_));
    ChangeMarkVisibility visibility{first, last, thumb.top, thumb.bottom};
    const ChangeMarkViewport viewport{first, last, static_cast<int>(thumb.bottom - thumb.top)};
    const int minimum = std::max(1, MulDiv(3, dpi_, 96));
    const auto paintMark = [&](size_t begin, size_t end, bool removed) {
        visibility.include(begin, end);
        const auto mark = changeMark(begin, end, rows, track.top, track.bottom, minimum, viewport);
        renderer_.fill(static_cast<float>(left), static_cast<float>(mark.top), static_cast<float>(r.right), static_cast<float>(mark.bottom),
            removed ? rgb(231,112,118) : rgb(151,195,121));
    };
    if (diff_) {
        for (const auto& change : diffChangeRanges_) {
            const size_t begin = wrapping() ? diffLayout_.rowStart(change.begin) : change.begin;
            const size_t end = wrapping() ? diffLayout_.rowStart(change.end) : change.end;
            paintMark(begin, end, change.removed);
        }
    } else for (const auto& change : gitChangeRanges_) {
        const size_t begin = wrapping() ? textLayout_.lineStart(change.begin) : change.begin;
        const size_t end = wrapping() ? textLayout_.lineStart(change.end) : change.end;
        paintMark(begin, end, change.begin == change.end);
    }
    const auto mask = visibility.mask();
    renderer_.fill(static_cast<float>(left), static_cast<float>(mask.top), static_cast<float>(r.right), static_cast<float>(mask.bottom), background);
}
void Viewer::paint() {
    if (csv_.active()) { csv_.paint(); return; }
    if (csvDiff_.active()) { csvDiff_.paint(); return; }
    Renderer::Paint paint(renderer_, window_); if (!paint) return;
    auto& dc = renderer_; dc.font(Renderer::Font::Ui);
    const auto r = contentRect();
    if (html_.active()) {
        dc.fill(r, background);
        dc.label({32, 32, std::max<LONG>(32, r.right - 32), r.bottom}, html_.status(), muted, DT_LEFT | DT_TOP | DT_WORDBREAK);
    } else if (image_) {
        dc.fill(r, background);
        const int margin = std::max(1, header_ / 3);
        const RECT bounds{margin, margin, r.right - margin, r.bottom - margin};
        if (!dc.drawImage(bounds, std::max(1, header_ / 4)))
            dc.label(bounds, L"Image cannot be rendered on this device.", muted, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    } else if (!document_) {
        dc.fill(r, background);
        RECT text{32, 48, std::max<LONG>(32, r.right - 32), r.bottom};
        if (!loadingDue_) dc.label(text, message_, muted, DT_LEFT | DT_TOP | DT_WORDBREAK);
    } else {
        const int body = contentTop(), middle = static_cast<int>(r.right) / 2;
        dc.font(Renderer::Font::Code);
        const int rows = std::max(0, (static_cast<int>(r.bottom) - body + cellHeight_ - 1) / cellHeight_);
        const size_t selectionStart = std::min(anchor_, caret_), selectionEnd = std::max(anchor_, caret_);
        std::vector<Token> tokens;
        const auto base = lineBase();
        for (int side = 0; side < (splitDiff() ? 2 : 1); ++side) {
            const int paneLeft = side ? middle + 1 : 0, paneRight = splitDiff() && !side ? middle : static_cast<int>(r.right);
            const int textLeft = paneLeft + textGutter();
            const int columns = std::max(0, (paneRight - textLeft) / cellWidth_ + 1);
            std::vector<Cell> cells(static_cast<size_t>(columns));
            for (int screenRow = 0; screenRow < rows; ++screenRow) {
                const int y = body + screenRow * cellHeight_; const size_t row = static_cast<size_t>(top_ + screenRow);
                auto wrapped = wrapping() && !diff_ && row < rowCount() ? textLayout_.row(*document_, row) : WrappedRow{};
                const size_t logicalRow = diff_ ? diffRow(row) : wrapping() ? wrapped.line : row;
                bool firstRow = !wrapping() || wrapped.begin == 0;
                Color rowBackground = background; DiffLine source; DiffRow change;
                if (diff_ && row < rowCount()) {
                    change = diff_->displayRow(logicalRow, inlineView_);
                    const bool after = inlineView_ ? change.after.number != 0 : side != 0;
                    source = after ? change.after : change.before;
                    if (wrapping()) {
                        wrapped = diffLayout_.textRow(*diff_, row, after);
                        firstRow = diffLayout_.row(row).continuation == 0;
                    }
                    if (source.number && change.changed) rowBackground = after ? addedBackground : removedBackground;
                    else if (!source.number) rowBackground = panel;
                } else if (!diff_ && row < rowCount() && logicalRow < gitChangedLines_.size() && gitChangedLines_[logicalRow]) rowBackground = addedBackground;
                dc.fill({paneLeft, y, paneRight, y + cellHeight_}, rowBackground);
                if (change.heading) continue;
                if (row >= rowCount() || (diff_ && !source.number)) continue;
                if (diff_ && inlineView_) {
                    if (firstRow && change.before.number) dc.label({0, y, std::min(paneRight, gutter_ - 14), y + cellHeight_}, std::to_wstring(change.before.number), muted, DT_RIGHT | DT_SINGLELINE);
                    if (firstRow && change.after.number) dc.label({gutter_, y, std::min(paneRight, textLeft - 14), y + cellHeight_}, std::to_wstring(change.after.number), muted, DT_RIGHT | DT_SINGLELINE);
                } else if (firstRow && !textOnly_) {
                    RECT number{paneLeft, y, std::min(paneRight, textLeft - 14), y + cellHeight_};
                    dc.label(number, diff_ ? std::to_wstring(source.number) : lineLabel(logicalRow, base), muted, DT_RIGHT | DT_SINGLELINE);
                }
                auto line = diff_ ? diff_->line(source) : document_->line(logicalRow);
                const size_t lineOffset = diff_ ? diff_->offset(source) : document_->lines[logicalRow];
                // The line break follows the whole line, also when the drawn part is cut.
                const size_t lineBreak = lineOffset + line.size();
                if (!textOnly_) line = line.substr(0, std::min(line.size(), maxLineColumns * 4));
                tokens.clear();
                LexState state = diff_ ? source.state : document_->states[logicalRow];
                lexLine(line, diff_ ? source.language : document_->language, state, &tokens);
                std::fill(cells.begin(), cells.end(), Cell{U' ', foreground, rowBackground, false});
                const int firstColumn = wrapping() ? wrapped.column : left_;
                int col = wrapping() ? wrapped.column : 0; size_t token = 0;
                const size_t end = wrapping() ? wrapped.end : line.size();
                const bool selectedSide = diff_ && edit_ && after_ ? (inlineView_ ? change.after.number != 0 : side != 0) : !splitDiff() || static_cast<bool>(side) == after_;
                TextSearchCursor highlightCursor;
                std::optional<TextMatch> highlight;
                if (findBar_.visible()) highlight = search_.pattern().next(line, highlightCursor, line.size());
                const int columnLimit = textOnly_ ? std::numeric_limits<int>::max() : static_cast<int>(maxLineColumns);
                size_t p = wrapping() ? wrapped.begin : 0;
                for (; p < end && col < firstColumn + columns && col < columnLimit;) {
                    const size_t begin = p; char32_t c = decodeUtf8(line, p);
                    const int width = c == '\t' ? 4 - col % 4 : std::max(1, cellWidth(c));
                    while (token < tokens.size() && tokens[token].end <= begin) ++token;
                    const auto style = token < tokens.size() && tokens[token].begin <= begin ? tokens[token].style : Style::Text;
                    const size_t offset = lineOffset + begin;
                    while (highlight && highlight->end <= begin) highlight = search_.pattern().next(line, highlightCursor, line.size());
                    const bool matched = highlight && begin >= highlight->begin && begin < highlight->end;
                    bool selected = offset >= selectionStart && offset < selectionEnd;
                    if (!columnRanges_.empty()) {
                        const auto next = std::upper_bound(columnRanges_.begin(), columnRanges_.end(), offset,
                            [](size_t p, const ColumnRange& range) { return p < range.begin; });
                        selected = next != columnRanges_.begin() && offset < std::prev(next)->end;
                    }
                    const Color bg = selectedSide && selected ? rgb(50, 70, 94) : matched ? rgb(92, 73, 34) : rowBackground;
                    if (c < 32) c = U' ';
                    for (int i = 0; i < width; ++i) {
                        const int x = col + i - firstColumn; if (x < 0 || x >= columns) continue;
                        const bool wideContinuation = cellWidth(c) == 2 && i == 1;
                        cells[x] = {i == 0 ? c : U' ', styles[static_cast<size_t>(style)], bg, wideContinuation};
                        if (i > 0 && col < firstColumn) cells[x] = {U' ', foreground, bg, false};
                    }
                    col += width;
                }
                // A selected line break shows as one selected cell after the
                // line's last character (an empty line's only cell), so a
                // multi-line selection shows whether it copies the break.
                if (selectedSide && columnRanges_.empty() && p == line.size() && end == line.size() && lineBreak == lineOffset + line.size() &&
                    lineBreak >= selectionStart && lineBreak < selectionEnd && col < columnLimit) {
                    const int x = col - firstColumn;
                    if (x >= 0 && x < columns) cells[x] = {U' ', foreground, rgb(50, 70, 94), false};
                }
                RECT clip{textLeft, body, paneRight, r.bottom}; dc.cells(textLeft, y, cellWidth_, cellHeight_, cells, columns, clip);
                if (selectedSide && !columnRanges_.empty()) {
                    const size_t firstByte = lineOffset + (wrapping() ? wrapped.begin : 0), lastByte = lineOffset + end;
                    auto range = std::lower_bound(columnRanges_.begin(), columnRanges_.end(), firstByte,
                        [](const ColumnRange& range, size_t p) { return range.end < p; });
                    const auto fill = [&](RECT bounds, Color color) { RECT clipped{}; if (IntersectRect(&clipped, &bounds, &clip)) dc.fill(clipped, color); };
                    const auto rangePoint = [&](size_t offset, bool trailing) -> std::optional<POINT> {
                        if (offset < firstByte || offset > lastByte) return {};
                        if (wrapping() && ((offset == lastByte && !trailing && end < line.size()) ||
                            (offset == firstByte && trailing && wrapped.begin))) return {};
                        int column = wrapping() ? wrapped.column : 0;
                        for (size_t p = wrapping() ? wrapped.begin : 0; p < offset - lineOffset;) {
                            const auto c = decodeUtf8(line, p); column += c == '\t' ? 4 - column % 4 : std::max(1, cellWidth(c));
                        }
                        return POINT{textLeft + (column - firstColumn) * cellWidth_, y};
                    };
                    for (; range != columnRanges_.end() && range->begin <= lastByte; ++range) {
                        const auto endPoint = rangePoint(range->end, range->trailing);
                        if (range->virtualWidth && endPoint) {
                            const int x = endPoint->x + range->padding * cellWidth_;
                            fill({x, y, x + range->virtualWidth * cellWidth_, y + cellHeight_}, rgb(50, 70, 94));
                        }
                        if (edit_ && caretVisible_ && GetFocus() == window_ && ime_.text().text.empty()) {
                            if (auto point = rangePoint(columnCaretAtEnd_ ? range->end : range->begin, columnCaretAtEnd_ && range->trailing)) {
                                point->x += (range->padding + (columnCaretAtEnd_ ? range->virtualWidth : 0)) * cellWidth_;
                                fill({point->x, y, point->x + 2, y + cellHeight_}, foreground);
                            }
                        }
                    }
                }
            }
        }
        if (splitDiff()) dc.fill({middle, body, middle + 1, r.bottom}, border);
        if (diff_) {
            dc.font(Renderer::Font::Ui);
            // File headings use the text color. A title spans all rows of its
            // heading; each row draws only its own part, so partly scrolled
            // titles keep their position.
            const auto fileHeading = [&](const DiffFile& file, size_t level, int top, int bottom) {
                if (!diff_->titles) { dc.label({14, top, r.right - 12, bottom}, wide(file.path), foreground); return; }
                const int first = top - static_cast<int>(level) * cellHeight_;
                dc.title({14, first, r.right - 12, first + static_cast<int>(DiffDocument::titleRows) * cellHeight_}, {0, top, r.right, bottom}, wide(file.path), foreground);
                // 1px borders above and below the whole title, like the pinned heading's.
                if (level == 0) dc.fill({0, top, r.right, top + 1}, border);
                if (level + 1 == DiffDocument::titleRows) dc.fill({0, bottom - 1, r.right, bottom}, border);
            };
            for (int screenRow = 0; screenRow < rows; ++screenRow) {
                const size_t row = static_cast<size_t>(top_ + screenRow);
                if (row >= rowCount()) break;
                const auto change = diff_->displayRow(diffRow(row), inlineView_);
                if (!change.heading) continue;
                const int y = body + screenRow * cellHeight_;
                dc.fill({0, y, r.right, y + cellHeight_}, panel);
                const auto file = diff_->fileForRow(diffRow(row), inlineView_);
                if (file && diff_->rows[file->row].heading == change.heading) {
                    const size_t index = diffRow(row), split = inlineView_ ? diff_->inlineOrder[index] / 2 : index;
                    fileHeading(*file, split - file->row, y, y + cellHeight_);
                } else dc.label({14, y, r.right - 12, y + cellHeight_}, wide(document_->line(change.heading - 1)), accent);
            }
            if (const auto file = body < r.bottom ? stickyFile() : nullptr) {
                // Paint after both panes so the filename stays fixed across
                // wrapping and horizontal scrolling, above all source cells.
                // The next file's heading slides it up one row at a time.
                const int push = stickyPush(file), top = body - push * cellHeight_;
                const int bottom = std::min(top + stickyRows(file) * cellHeight_, static_cast<int>(r.bottom));
                dc.fill({0, body, r.right, bottom}, panel);
                for (int level = push; level < stickyRows(file); ++level)
                    fileHeading(*file, static_cast<size_t>(level), top + level * cellHeight_, std::min(top + (level + 1) * cellHeight_, bottom));
                dc.fill({0, bottom - 1, r.right, bottom}, border);
            }
        }
        if (edit_ && columnRanges_.empty() && caretVisible_ && GetFocus() == window_ && ime_.text().text.empty()) {
            const auto point = caretPoint();
            const RECT caret{point.x, point.y, point.x + 2, point.y + cellHeight_};
            const RECT bodyRect{textGutter() + (splitDiff() ? middle + 1 : 0), body + stickyRows() * cellHeight_, r.right, r.bottom};
            RECT clipped{};
            if (IntersectRect(&clipped, &caret, &bodyRect)) dc.fill(clipped, foreground);
        }
        if (edit_ && GetFocus() == window_) dc.composition(ime_.text(), caretPoint(), cellWidth_, cellHeight_, inputRect());
    }
    paintGitMarks();
    if (!html_.active()) scrollbars_.paint(window_, dc, background);
}
LRESULT CALLBACK Viewer::procedure(HWND w, UINT m, WPARAM a, LPARAM b) {
    auto* self = reinterpret_cast<Viewer*>(GetWindowLongPtrW(w, GWLP_USERDATA));
    if (m == WM_NCCREATE) { self = static_cast<Viewer*>(reinterpret_cast<CREATESTRUCTW*>(b)->lpCreateParams); self->window_ = w; SetWindowLongPtrW(w, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self)); }
    return self ? self->handle(m, a, b) : DefWindowProcW(w, m, a, b);
}
LRESULT Viewer::handle(UINT m, WPARAM a, LPARAM b) {
    if (html_.active() && (m == WM_MOUSEWHEEL || m == WM_MOUSEHWHEEL || m == WM_VSCROLL || m == WM_HSCROLL)) return 0;
    LRESULT result = 0;
    if (scrollbars_.handle(window_, m, a, b, result)) return result;
    if (csv_.active() && m == WM_KEYDOWN && findKey(MSG{window_, m, a, b, 0, {0, 0}})) return 0;
    if (csv_.active() && csv_.handle(m, a, b, result)) return result;
    if (csvDiff_.active()) {
        // The table is read only: Ctrl+F switches to the patch to search it,
        // and keys and input never reach the hidden editable diff.
        if (m == WM_KEYDOWN && findKey(MSG{window_, m, a, b, 0, {0, 0}})) return 0;
        if (m == WM_KEYDOWN && a == 'S' && (GetKeyState(VK_CONTROL) & 0x8000)) { if (edit_ && save) save(); return 0; }
        if (m == WM_SYSKEYDOWN || m == WM_IME_STARTCOMPOSITION || m == WM_IME_COMPOSITION || m == WM_IME_ENDCOMPOSITION) return DefWindowProcW(window_, m, a, b);
        if (csvDiff_.handle(m, a, b, result)) return result;
        if (m == WM_KEYDOWN) return 0;
    }
    switch (m) {
    case WM_PAINT: paint(); return 0;
    case WM_ERASEBKGND: return 1;
    case WM_SIZE: stopSelection(); clearColumns(); scrollbars(); findLayout(); htmlLayout(); caretPosition(); InvalidateRect(window_, nullptr, FALSE); return 0;
    case WM_MOVE: htmlLayout(); return 0;
    case WM_SETTINGCHANGE: caretPosition(); return 0;
    case WM_SETFOCUS: caretPosition(); if (focused) focused(); if (html_.active()) html_.focus(); return 0;
    case WM_KILLFOCUS:
        stopSelection();
        ime_.clear();
        highSurrogate_ = 0; caretVisible_ = false; KillTimer(window_, caretTimer); DestroyCaret();
        InvalidateRect(window_, nullptr, FALSE); return 0;
    case WM_TIMER:
        if (a == loadingTimer) {
            // A queued timer from the previous tab must not shorten this wait.
            if (loadingDue_ && GetTickCount64() >= loadingDue_) {
                KillTimer(window_, loadingTimer); loadingDue_ = 0;
                InvalidateRect(window_, nullptr, FALSE);
            }
            return 0;
        }
        if (a == selectionTimer) { scrollSelection(); return 0; }
        if (a == findTimer) { searchSlice(); return 0; }
        if (a == caretTimer && edit_ && GetFocus() == window_ && GetCaretBlinkTime() != INFINITE) {
            caretVisible_ = !caretVisible_; InvalidateRect(window_, nullptr, FALSE);
        }
        return 0;
    case WM_DESTROY: setFileDropTarget(nullptr); html_.close(); stopLoading(); stopSelection(); ime_.clear(); KillTimer(window_, caretTimer); KillTimer(window_, findTimer); return 0;
    case WM_SHOWWINDOW: if (!a) { stopSelection(); ime_.cancel(window_); } break;
    case WM_SETCURSOR:
        if (image_ && LOWORD(b) == HTCLIENT) { SetCursor(LoadCursorW(nullptr, IDC_ARROW)); return TRUE; }
        return DefWindowProcW(window_, m, a, b);
    case WM_GETDLGCODE: return DLGC_WANTARROWS | DLGC_WANTCHARS;
    case WM_MBUTTONDOWN: case WM_MBUTTONDBLCLK:
    case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: {
        SetFocus(window_);
        const POINT point{GET_X_LPARAM(b), GET_Y_LPARAM(b)};
        if (!document_) return 0;
        if (html_.active() || csv_.active()) return 0;
        if (point.y < contentTop() + stickyRows() * cellHeight_) return 0;
        if (point.x >= contentRect().right || point.y >= contentRect().bottom || !rowCount()) return 0;
        stopSelection(); clearColumns(); ime_.cancel(window_);
        revealFind_ = false;
        bool after = splitDiff() && point.x >= contentRect().right / 2;
        if (diff_ && inlineView_ && rowCount()) {
            const size_t row = std::min(rowCount() - 1, static_cast<size_t>((point.y - contentTop()) / cellHeight_ + top_));
            after = diff_->displayRow(diffRow(row), true).after.number != 0;
        }
        const bool extend = (GetKeyState(VK_SHIFT) & 0x8000) && (!splitDiff() || after == after_);
        after_ = after;
        if (m == WM_MBUTTONDOWN || m == WM_MBUTTONDBLCLK) {
            const int origin = textGutter() + (splitDiff() && after_ ? contentRect().right / 2 + 1 : 0);
            columnStart_ = std::clamp((static_cast<int>(point.x) - origin + cellWidth_ / 2) / cellWidth_ + left_, 0, static_cast<int>(maxLineColumns));
            columnStartRow_ = std::min(rowCount() - 1, static_cast<size_t>((point.y - contentTop()) / cellHeight_ + top_));
            columnDragging_ = true;
        }
        if (m == WM_LBUTTONDBLCLK) {
            stopSelection();
            WordRange word{anchor_, caret_};
            position(point.x, point.y, nullptr, &word);
            anchor_ = word.begin; caret_ = word.end; caretTrailing_ = false;
            caretPosition(); InvalidateRect(window_, nullptr, FALSE); return 0;
        }
        if (!extend && !columnDragging_) anchor_ = position(point.x, point.y);
        selecting_ = true; SetCapture(window_); SetTimer(window_, selectionTimer, 50, nullptr);
        extendSelection(point.x, point.y); return 0;
    }
    case WM_MOUSEMOVE:
        if (selecting_) {
            if (!(a & (columnDragging_ ? MK_MBUTTON : MK_LBUTTON))) stopSelection();
            else extendSelection(GET_X_LPARAM(b), GET_Y_LPARAM(b));
        }
        return 0;
    case WM_MBUTTONUP: case WM_LBUTTONUP:
        if (selecting_ && columnDragging_ == (m == WM_MBUTTONUP)) { extendSelection(GET_X_LPARAM(b), GET_Y_LPARAM(b)); stopSelection(); }
        return 0;
    case WM_CANCELMODE: case WM_CAPTURECHANGED: stopSelection(); return 0;
    case WM_MOUSEWHEEL:
        if (const int notches = wheelNotches(wheel_, GET_WHEEL_DELTA_WPARAM(a))) {
            if (const int rows = wheelRows(notches, visibleRows(), 1000000)) scroll(-rows, 0);
        }
        return 0;
    case WM_VSCROLL: case WM_HSCROLL: {
        const bool vertical = m == WM_VSCROLL; int& pos = vertical ? top_ : left_;
        SCROLLINFO info{sizeof(info), SIF_ALL, 0, 0, 0, 0, 0}; GetScrollInfo(window_, vertical ? SB_VERT : SB_HORZ, &info);
        if (vertical && tailPreview()) {
            switch (LOWORD(a)) {
            case SB_LINEUP: scroll(-1, 0); break; case SB_LINEDOWN: scroll(1, 0); break;
            case SB_PAGEUP: scroll(csv_.active() ? -csv_.page() : -visibleRows(), 0); break;
            case SB_PAGEDOWN: scroll(csv_.active() ? csv_.page() : visibleRows(), 0); break;
            case SB_TOP: seekFileByte(0); break;
            case SB_BOTTOM: seekFileByte(std::numeric_limits<uint64_t>::max()); break;
            case SB_THUMBTRACK: case SB_THUMBPOSITION: {
                const int maximum = std::max(0, info.nMax - static_cast<int>(info.nPage) + 1);
                const int tracked = scrollbars_.trackPosition(SB_VERT, info.nTrackPos);
                seekFileByte(tracked >= maximum ? std::numeric_limits<uint64_t>::max() :
                    scaleFileBytes(static_cast<uint64_t>(std::max(0, tracked)), maximum, document_->fileBytes));
                break;
            }
            default: break;
            }
            return 0;
        }
        switch (LOWORD(a)) {
        case SB_LINEUP: --pos; break; case SB_LINEDOWN: ++pos; break;
        case SB_PAGEUP: pos -= static_cast<int>(info.nPage); break; case SB_PAGEDOWN: pos += static_cast<int>(info.nPage); break;
        case SB_THUMBTRACK: case SB_THUMBPOSITION: pos = scrollbars_.trackPosition(vertical ? SB_VERT : SB_HORZ, info.nTrackPos); break;
        case SB_TOP: pos = 0; break; case SB_BOTTOM: pos = info.nMax; break;
        default: return 0;
        }
        scroll(0, 0); return 0;
    }
    case WM_SYSKEYDOWN: case WM_KEYDOWN:
        if (html_.active()) return DefWindowProcW(window_, m, a, b);
        if (ime_.active()) return DefWindowProcW(window_, m, a, b);
        if (edit_ && !(GetKeyState(VK_CONTROL) & 0x8000) && (GetKeyState(VK_SHIFT) & 0x8000) &&
            (GetKeyState(VK_MENU) & 0x8000) && (a == VK_UP || a == VK_DOWN)) {
            revealFind_ = false;
            stopSelection(); clearColumns();
            size_t anchor = 0, caret = 0;
            if (editSelection(anchor, caret) && edit_->moveLines(anchor, caret, a == VK_DOWN)) { anchor_ = anchor; caret_ = caret; edited(); }
            return 0;
        }
        if (m == WM_SYSKEYDOWN) break;
        if (a == VK_ESCAPE && (selecting_ || !columnRanges_.empty())) {
            stopSelection(); clearColumns(); caretPosition(); InvalidateRect(window_, nullptr, FALSE); return 0;
        }
        if (findKey(MSG{window_, m, a, b, 0, {0, 0}})) return 0;
        if (a == VK_ESCAPE && !diff_ && escaped && escaped()) return 0;
        // J and K move to the next and previous file of a diff shown one file at a time.
        if ((a == 'J' || a == 'K') && !edit_ && !shownDiffFile().empty() &&
            !(GetKeyState(VK_CONTROL) & 0x8000) && !(GetKeyState(VK_SHIFT) & 0x8000) && !(GetKeyState(VK_MENU) & 0x8000)) {
            if (a == 'J') showDiffFile(diffFile_ + 1); else if (diffFile_) showDiffFile(diffFile_ - 1);
            return 0;
        }
        revealFind_ = false;
        if (edit_) {
            const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0, shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            if (ctrl && a == 'S') { if (save) save(); return 0; }
            if (ctrl && a == 'X') { cut(); return 0; }
            if ((ctrl && a == 'V') || (shift && a == VK_INSERT)) { replace(utf8(clipboardText(window_)), true); return 0; }
            if (ctrl && (a == 'Z' || a == 'Y')) { undo(a == 'Y' || shift); return 0; }
            if (a == VK_DELETE || a == VK_BACK) {
                if (!columnRanges_.empty()) {
                    replaceColumnSelection("", false, a == VK_DELETE ? ColumnErase::Forward : ctrl ? ColumnErase::WordBackward : ColumnErase::Backward);
                    return 0;
                }
                size_t anchor = 0, caret = 0;
                if (!editSelection(anchor, caret)) return 0;
                if (anchor == caret) {
                    if (a == VK_BACK) anchor = ctrl ? edit_->previousWord(caret) : edit_->previous(caret); else caret = edit_->next(caret);
                    anchor_ = diff_ ? diff_->patchOffset(anchor) : anchor; caret_ = diff_ ? diff_->patchOffset(caret) : caret;
                }
                replace(""); return 0;
            }
            if (a == VK_TAB) { if (shift) outdent(); else replace("\t"); return 0; }
            if (a == VK_LEFT || a == VK_RIGHT || a == VK_UP || a == VK_DOWN || a == VK_HOME || a == VK_END || a == VK_PRIOR || a == VK_NEXT) { moveCaret(a, shift, ctrl); return 0; }
        }
        if ((GetKeyState(VK_CONTROL) & 0x8000) && a == 'C') { copy(); return 0; }
        if ((GetKeyState(VK_CONTROL) & 0x8000) && a == 'A') { selectAll(); return 0; }
        if (a == VK_UP) scroll(-1, 0); else if (a == VK_DOWN) scroll(1, 0);
        else if (a == VK_LEFT) scroll(0, -4); else if (a == VK_RIGHT) scroll(0, 4);
        else if (a == VK_PRIOR) scroll(-visibleRows(), 0); else if (a == VK_NEXT) scroll(visibleRows(), 0);
        else if (a == VK_HOME) { if (tailPreview()) seekFileByte(0); else { top_ = left_ = 0; scroll(0, 0); } }
        else if (a == VK_END && document_) { if (tailPreview()) seekFileByte(std::numeric_limits<uint64_t>::max()); else { top_ = static_cast<int>(rowCount()); scroll(0, 0); } }
        return 0;
    case WM_CHAR:
        if (html_.active()) return 0;
        if (ime_.active()) return 0;
        if (edit_ && a != 0x7f && !(GetKeyState(VK_CONTROL) & 0x8000) && (a >= 32 || a == '\r')) {
            const wchar_t c = static_cast<wchar_t>(a);
            if (c >= 0xd800 && c <= 0xdbff) { highSurrogate_ = c; return 0; }
            std::wstring text; if (highSurrogate_) { text += highSurrogate_; highSurrogate_ = 0; } text += c;
            replace(utf8(text));
        }
        return 0;
    case WM_IME_SETCONTEXT: case WM_INPUTLANGCHANGE: case WM_IME_NOTIFY:
    case WM_IME_STARTCOMPOSITION: case WM_IME_ENDCOMPOSITION: case WM_IME_COMPOSITION:
        if (!edit_ && (m == WM_IME_STARTCOMPOSITION || m == WM_IME_COMPOSITION)) return 0;
        return ime_.handle(window_, m, a, b, [this] { caretPosition(); },
            [this](std::wstring text) { if (edit_) replace(utf8(text)); });
    case WM_CONTEXTMENU: {
        if (image_ || html_.active()) return 0;
        revealFind_ = false;
        HMENU menu = CreatePopupMenu(); AppendMenuW(menu, MF_STRING | (hasSelection() ? 0 : MF_GRAYED), 1, L"Copy\tCtrl+C"); AppendMenuW(menu, MF_STRING, 2, L"Select all\tCtrl+A");
        if (edit_) {
            size_t anchor = 0, caret = 0;
            const auto flags = MF_STRING | (editSelection(anchor, caret) ? 0 : MF_GRAYED);
            AppendMenuW(menu, flags, 3, L"Cut\tCtrl+X"); AppendMenuW(menu, flags, 4, L"Paste\tCtrl+V"); AppendMenuW(menu, flags, 5, L"Undo\tCtrl+Z"); AppendMenuW(menu, flags, 6, L"Redo\tCtrl+Y"); AppendMenuW(menu, MF_STRING, 7, L"Save\tCtrl+S");
        }
        POINT p{GET_X_LPARAM(b), GET_Y_LPARAM(b)}; if (p.x == -1) { p = {gutter_, header_}; ClientToScreen(window_, &p); }
        const UINT command = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, p.x, p.y, 0, window_, nullptr); DestroyMenu(menu);
        if (command == 1) copy(); else if (command == 2) selectAll();
        else if (edit_) { if (command == 3) cut(); else if (command == 4) replace(utf8(clipboardText(window_)), true); else if (command == 5 || command == 6) undo(command == 6); else if (command == 7 && save) save(); }
        return 0;
    }
    default: return DefWindowProcW(window_, m, a, b);
    }
    return DefWindowProcW(window_, m, a, b);
}
}

size_t poppy::Viewer::documentBytes() const {
    size_t bytes = textLayout_.bytes() + diffLayout_.bytes() + (document_ ? document_->text.capacity() + document_->lines.capacity() * sizeof(uint32_t) + document_->states.capacity() * sizeof(LexState) : 0);
    bytes += csv_.bytes() + csvDiff_.bytes();
    bytes += columnRanges_.capacity() * sizeof(ColumnRange);
    bytes += fileLineBytes_.capacity() * sizeof(uint32_t);
    bytes += gitChangedLines_.capacity() / 8;
    bytes += gitChangeRanges_.capacity() * sizeof(LineChange);
    bytes += diffChangeRanges_.capacity() * sizeof(DiffChange);
    if (gitBefore_) bytes += gitBefore_->text.capacity() + gitBefore_->lines.capacity() * sizeof(uint32_t) + gitBefore_->states.capacity() * sizeof(LexState);
    if (diff_) {
        bytes += diff_->rows.capacity() * sizeof(DiffRow) + diff_->inlineOrder.capacity() * sizeof(uint32_t) + diff_->files.capacity() * sizeof(DiffFile);
        bytes += diff_->workingLines.capacity() * sizeof(DiffDocument::WorkingLine);
        if (edit_) bytes += edit_->document.text.capacity() + edit_->baseline.capacity();
        if (diffBefore_) bytes += diffBefore_->text.capacity() + diffBefore_->lines.capacity() * sizeof(uint32_t) + diffBefore_->states.capacity() * sizeof(LexState);
        for (const auto& file : diff_->files) bytes += file.path.capacity();
    }
    if (image_) bytes += image_->pixels.capacity() * 2; // CPU pixels and the device bitmap.
    return bytes;
}
