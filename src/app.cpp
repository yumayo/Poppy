#include "dock_layout.h"
#include <deque>
#include "viewer.h"
#include "terminal_pane.h"
#include "project_runtime.h"
#include "shutdown_progress.h"
#include "tree.h"
#include "git_changes.h"
#include "git_history.h"
#include "git_ignore.h"
#include "git_commit_pane.h"
#include "activity_button.h"
#include "layout_config.h"
#include "quick_open.h"
#include "search_pane.h"
#include "file_name.h"
#include "clipboard_image.h"
#include "project_provider.h"
#include "file_changes.h"
#include "explorer_history.h"
#include "explorer_clipboard.h"
#include "explorer_clipboard_paths.h"
#include "file_drop.h"
#include "status_bar.h"
#include "editor_tabs.h"
#include "tab_layout.h"
#include "pending_load.h"
#include <commctrl.h>
#include <dwmapi.h>
#include <shobjidl.h>
#include <shlobj.h>
#include <shellapi.h>
#include <shlwapi.h>
#include <algorithm>
#include <array>
#include <cstdlib>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <utility>
#include <stdexcept>

namespace poppy {
namespace {
constexpr UINT_PTR timerId = 1;
constexpr UINT_PTR tabDragTimerId = 2;
constexpr size_t maxEntries = 10000, maxTreeNodes = 50000, maxLines = 1000000;
constexpr int explorerCommand = 2, gitCommand = 3, searchCommand = 7, contextCommand = 8;
constexpr UINT gitViewTreeCommand = 0x5301, gitViewListCommand = 0x5302;
// Diff side choices, in DiffSide order.
constexpr UINT diffSideCommand = 0x5311;
// Controls of a Git diff or comparison tab, shown left of its modes.
enum class DiffControl { OneFile, PreviousFile, FileNumber, NextFile, FullFile, Context, Side };
const wchar_t* diffSideLabel(DiffSide side) {
    return side == DiffSide::Before ? L"変更前のみ" : side == DiffSide::After ? L"変更後のみ" : L"両方表示";
}
enum class Sidebar { Explorer, Git, Search, Context };
// CONTEXT shows this project-root folder as its own Explorer.
constexpr wchar_t contextFolderName[] = L".context";
using Entry = ProviderEntry;
struct Node {
    ResourceId path; uint64_t id;
    bool directory, loaded = false, loading = false, reparse = false;
    // Keep expansion intent while loading, even when an empty item cannot expand.
    bool expandRequested = false;
    // Loading only so CONTEXT can reach a nested .context; Explorer stays collapsed.
    bool preload = false;
    // The last listing failed; CONTEXT retries it only after a refresh.
    bool loadFailed = false;
    bool unsupported = false, truncated = false, ignored = false; std::wstring label;
};
bool explorerLess(uintptr_t a, uintptr_t b) {
    const auto x = reinterpret_cast<const Node*>(a), y = reinterpret_cast<const Node*>(b);
    if (x->directory != y->directory) return x->directory;
    const auto left = x->unsupported ? x->label : x->path.filename().native();
    const auto right = y->unsupported ? y->label : y->path.filename().native();
    // Use Windows' case-insensitive natural order for both Windows and WSL.
    const int order = StrCmpLogicalW(left.c_str(), right.c_str());
    if (order) return order < 0;
    // WSL can contain distinct names that differ only in case or zero padding.
    return CompareStringOrdinal(left.c_str(), -1, right.c_str(), -1, FALSE) == CSTR_LESS_THAN;
}
struct DirectoryResult : ProviderListing { std::unordered_set<std::string> ignored; };

std::unordered_set<std::string> ignoredNames(ProjectProvider& provider, const ResourceId& directory, const std::vector<std::string>& names,
    const std::atomic<bool>* cancelled) {
    return gitIgnoredNames(names, [&](const std::vector<std::string>& arguments) -> std::optional<std::string> {
        std::vector<std::wstring> args;
        for (const auto& arg : arguments) args.push_back(wide(arg));
        const auto result = provider.git(args, directory, cancelled);
        if (result.code > 1) return std::nullopt;
        // Process-launch/timeout failures also use code 1, with an error.
        if (result.code == 1 && !result.error.empty()) return std::nullopt;
        return result.output;
    });
}
// A read-only document has no buffer: a binary view, or binary content shown
// as text. toggle means Esc switches the tab between text and binary views.
struct FileResult { std::shared_ptr<EditBuffer> buffer; std::shared_ptr<Document> document; std::wstring error; std::shared_ptr<const ImagePreview> image; bool binary = false, readOnly = false, toggle = false; };
// Strict reports binary content as an error. Auto shows binary content, and
// unregistered files that look binary, in the binary view.
enum class BinaryView { Strict, Auto, Text, Binary };
using Tab = EditorTab;
std::wstring tabKey(const Tab& tab) {
    if (!tab.terminalId.empty()) return L"terminal:" + wide(tab.terminalId);
    return pathKey(tab.path) + L"\n" + std::to_wstring(static_cast<int>(tab.diffKind)) + L"\n" + wide(tab.revision) +
        (tab.diffKind == GitDiffKind::Commit && !tab.diff ? L"\nrevision" : L"") + (tab.allChanges ? L"\nall" : L"") + (tab.gitRoot.empty() ? L"" : L"\n" + pathKey(tab.gitRoot)) +
        (tab.comparePath.empty() ? L"" : L"\nfile:" + pathKey(tab.comparePath));
}
// A pane can show the same tab as a file or as its Git diff.
std::wstring diffLoadKey(const Tab& tab) { return tabKey(tab) + (tab.diff ? L"\ndiff" : L"\nfile"); }
std::wstring tabTitle(const Tab& tab) {
    if (!tab.comparePath.empty()) return tab.comparePath.filename().native() + L" ↔ " + tab.path.filename().native() + L" (diff)";
    auto title = tab.allChanges ? L"All Changes · " + tab.path.filename().native() : tab.path.filename().native();
    if (tab.diffKind == GitDiffKind::Compare) {
        const auto start = tab.revision.find(".."), end = tab.revision.find_first_not_of('.', start);
        title += (end != std::string::npos && end - start == 3 ? L" · Merge changes " : L" · Compare ") +
            wide(tab.revision.substr(0, 8)) + L" → " + wide(end == std::string::npos ? "?" : tab.revision.substr(end, 8));
    } else if (tab.diffKind == GitDiffKind::Commit) title += L" · " + wide(tab.revision.substr(0, 8));
    else if (tab.diffKind == GitDiffKind::Staged) title += L" · Staged";
    else if (tab.diffKind != GitDiffKind::Automatic) title += L" · Changes";
    return title + (tab.diff ? L" (diff)" : L"");
}
struct TabDrop { size_t position; RECT marker; int group = 0; DockSide side = DockSide::Center; bool inStrip = false; };
struct EditorGroup {
    RECT tabs{}, body{}, tools{}, add{}, dropdown{}, paging{}, diffTools{};
    std::vector<std::pair<DiffControl, RECT>> diffControls;
    std::vector<size_t> indices, starts;
    size_t firstRow = 0, rows = 0;
    bool overflow() const { return starts.size() > rows; }
    LONG tabRight(LONG y) const {
        LONG right = tabs.right;
        for (const auto& rect : {diffTools, tools, add, dropdown, paging})
            if (y >= rect.top && y < rect.bottom && rect.right > rect.left) right = std::min(right, rect.left);
        return right;
    }
    RECT pageButton(bool next) const {
        auto rect = paging;
        const LONG middle = rect.left + (rect.right - rect.left) / 2;
        if (next) rect.left = middle; else rect.right = middle;
        return rect;
    }
};
struct TabDrag {
    size_t index;
    POINT origin, point;
    RECT source;
    bool active = false;
    std::optional<TabDrop> target;
};
struct GitEntry { ResourceId path; wchar_t state; bool staged = false, changed = false; char index = ' ', worktree = ' '; std::string previousPath; };
struct GitResult {
    ResourceId root; std::wstring branch, error; std::vector<GitEntry> entries; size_t changed = 0, untracked = 0; bool truncated = false, unsupportedNames = false;
    // The repository root has a .context folder, shown by its own CONTEXT button.
    bool context = false;
};
struct GitWorkspace {
    GitRepositoryScan scan;
    std::vector<std::shared_ptr<GitResult>> repositories;
    std::vector<ResourceId> roots;
    std::map<std::wstring, wchar_t> states;
    std::wstring error, warning;
    size_t changed = 0, untracked = 0;
    bool truncated = false, unsupportedNames = false;
    const GitResult* repository(const ResourceId& path) const {
        const auto root = gitRepositoryFor(roots, path);
        for (const auto& repo : repositories) if (pathKey(repo->root) == pathKey(root)) return repo.get();
        return nullptr;
    }
};
struct SourceNode { std::wstring path; size_t entry = noGitChange; bool directory = false, staged = false, group = false; size_t repository = 0; };
enum class HistoryKind { Branch, Commit, Directory, File, More, Message, Repository, Source, Compare, CompareSwap, CompareMode };
struct GitComparison {
    std::string baseRef, headRef, baseName, headName;
    bool mergeBase = true;
    uint64_t request = 0;
};
struct HistoryNode {
    HistoryKind kind; std::string ref, revision; ResourceId path;
    bool loaded = false, loading = false; size_t count = 0;
    uint64_t generation = 0;
    ResourceId root = {};
    bool current = false;
    SourceNode source = {};
    std::vector<GitCommitFile> files = {};
    std::wstring message = {};
    GitDiffKind diffKind = GitDiffKind::Commit;
    std::shared_ptr<GitComparison> comparison = {};
};
std::vector<std::wstring> gitArguments(const std::vector<std::string>& args) {
    std::vector<std::wstring> result; result.reserve(args.size());
    for (const auto& arg : args) result.push_back(wide(arg));
    return result;
}

COLORREF stateColor(wchar_t state) {
    return state == L'U' || state == L'D' ? RGB(231,112,118) : state == L'?' || state == L'A' ? accent : RGB(224,192,128);
}

std::shared_ptr<FileResult> readDocument(ProjectProvider& provider, const ResourceId& path, FileReadMode mode = FileReadMode::Full, uint64_t offset = 0, BinaryView view = BinaryView::Strict) {
    auto result = std::make_shared<FileResult>();
    // A video is played from its file and never read as text.
    if (isVideoExtension(path.extension().native())) { result->error = L"Video files can only be played, not shown as text."; return result; }
    auto file = provider.readFile(path, isImageExtension(path.extension().native()) ? FileReadMode::Full : mode, offset);
    if (!file.error.empty()) { result->error = file.error; return result; }
    if (isImageExtension(path.extension().native())) {
        try { result->image = decodeImage(file.bytes); }
        catch (const std::exception& error) { result->error = wide(error.what()); }
        return result;
    }
    auto bytes = std::move(file.bytes); auto buffer = std::make_shared<EditBuffer>(); auto document = std::shared_ptr<Document>(buffer, &buffer->document); std::string error;
    if (view == BinaryView::Strict) {
        if (!decodeText(bytes, document->text, document->encoding, error)) { result->error = wide(error); return result; }
    } else {
        std::string_view raw = bytes;
        const bool registered = registeredTextExtension(utf8(path.extension().native()));
        bool hex = view == BinaryView::Binary || (view == BinaryView::Auto && !registered && looksBinary(raw)), lossy = false;
        if (!hex && !decodeText(bytes, document->text, document->encoding, error)) {
            if (view != BinaryView::Text) hex = true;
            else lossy = true;
        }
        result->toggle = !registered || hex || lossy;
        if (hex || lossy) {
            // Neither view can be saved back to the file's bytes, so both are read only.
            uint64_t base = 0;
            if (file.tail) {
                // A large file is shown from its first window, which starts at
                // byte 0, after a UTF-8 BOM at 3, or for UTF-16 at 2 behind a
                // decoding BOM that is also the file's own first two bytes.
                file = provider.readFile(path, FileReadMode::Window, 0);
                if (!file.error.empty()) { result->error = file.error; return result; }
                bytes = std::move(file.bytes); raw = bytes;
                base = file.offset == 2 ? 0 : file.offset;
            }
            auto shown = std::make_shared<Document>();
            if (hex) { shown->text = hexDump(raw, base, file.tail ? file.fileBytes : raw.size()); shown->language = Language::Hex; }
            else if (!lossyText(raw, shown->text, error)) { result->error = wide(error); return result; }
            if (static_cast<size_t>(std::count(shown->text.begin(), shown->text.end(), '\n')) >= maxLines) { result->error = L"This file exceeds the 1,000,000-line preview limit."; return result; }
            shown->encoding = "Binary"; shown->fileBytes = file.tail ? file.fileBytes : raw.size();
            indexDocument(*shown);
            result->binary = hex; result->readOnly = true; result->document = std::move(shown); return result;
        }
    }
    if (static_cast<size_t>(std::count(document->text.begin(), document->text.end(), '\n')) >= maxLines) { result->error = L"This file exceeds the 1,000,000-line preview limit."; return result; }
    document->language = path.filename() == L"CMakeLists.txt" ? Language::Config : languageFor(utf8(path.extension().native()));
    if (file.tail) {
        document->tail = true; document->tailOffset = file.offset; document->tailEndOffset = file.endOffset; document->fileBytes = file.fileBytes; document->tailChunkLines = file.chunkLines;
        indexDocument(*document);
        // A large CSV's window can be edited and saved in place of its bytes.
        if (isCsvExtension(path.extension().native()) && !file.version.empty() && buffer->initializeWindow(std::move(bytes))) {
            buffer->fileVersion = std::move(file.version); result->buffer = buffer;
        }
        result->document = std::move(document); return result;
    }
    indexDocument(*document); buffer->initialize(std::move(bytes)); buffer->fileVersion = std::move(file.version); result->buffer = std::move(buffer); result->document = std::move(document); return result;
}
std::wstring largeFileStatus(const FileResult& result) {
    return L"Large file · " + formatByteSize(result.document->fileBytes) + (result.buffer ? L" · Ctrl+S: save the loaded rows" : L" · READ ONLY");
}
std::shared_ptr<Document> readWorkingBase(ProjectProvider& provider, const ResourceId& root, const std::string& relative, Language language, const std::atomic<bool>* cancelled) {
    const auto entries = provider.git({L"git.exe", L"--literal-pathspecs", L"--no-optional-locks", L"ls-files", L"--stage", L"-z", L"--", wide(relative)}, root, cancelled);
    if (entries.code) return {};
    std::string object;
    for (size_t at = 0; at < entries.output.size();) {
        const auto end = entries.output.find('\0', at);
        if (end == std::string::npos) return {};
        const auto entry = entries.output.substr(at, end - at); at = end + 1;
        const auto space = entry.find(' '), stage = entry.find(' ', space + 1), tab = entry.find('\t', stage + 1);
        if (space == entry.npos || stage == entry.npos || tab == entry.npos) return {};
        if (entry.substr(stage + 1, tab - stage - 1) != "0" && entry.substr(stage + 1, tab - stage - 1) != "2") continue;
        if (entry.substr(0, space) != "100644" && entry.substr(0, space) != "100755") return {};
        object = entry.substr(space + 1, stage - space - 1); break;
    }
    auto document = std::make_shared<Document>(); document->language = language;
    if (!object.empty()) {
        if (object.find_first_not_of("0123456789abcdef") != object.npos) return {};
        const auto blob = provider.git({L"git.exe", L"--no-optional-locks", L"cat-file", L"blob", wide(object)}, root, cancelled);
        std::string error;
        if (blob.code || !decodeText(blob.output, document->text, document->encoding, error) ||
            static_cast<size_t>(std::count(document->text.begin(), document->text.end(), '\n')) >= maxLines) return {};
    }
    indexDocument(*document); return document;
}
std::wstring trimmed(std::string text) { while (!text.empty() && (text.back() == '\r' || text.back() == '\n')) text.pop_back(); return wide(text); }
std::shared_ptr<GitResult> readGit(ProjectProvider& provider, const ResourceId& directory, const std::atomic<bool>* cancelled) {
    auto result = std::make_shared<GitResult>();
    auto root = provider.git({L"git.exe", L"--no-optional-locks", L"rev-parse", L"--show-toplevel"}, directory, cancelled);
    if (root.code) { if (root.code != 128 || root.output.find("not a git repository") == std::string::npos) result->error = root.error; return result; }
    if (directory.wsl() && !validUtf8(root.output)) { result->error = L"The Git repository root is not a UTF-8 path."; return result; }
    const auto repository = directory.at(utf8(trimmed(root.output)));
    // A removed/invalid .git candidate must not make Git walk up to an
    // unrelated parent worktree. Reject it before reading branch or status.
    if (!directory.contains(repository)) return result;
    result->root = repository;
    auto branch = provider.git({L"git.exe", L"--no-optional-locks", L"symbolic-ref", L"--short", L"-q", L"HEAD"}, result->root, cancelled);
    if (branch.code == 0) result->branch = trimmed(branch.output);
    else {
        auto head = provider.git({L"git.exe", L"--no-optional-locks", L"rev-parse", L"--short", L"HEAD"}, result->root, cancelled);
        result->branch = head.code == 0 ? trimmed(head.output) + L" (detached)" : L"HEAD";
    }
    auto status = provider.git(gitArguments(gitStatusArguments()), result->root, cancelled);
    if (status.code) { result->error = status.error; return result; }
    for (const auto& entry : parseGitStatus(status.output)) {
        const char x = entry.index, y = entry.worktree;
        if (directory.wsl() && (!validUtf8(entry.path) || !validUtf8(entry.previousPath))) { result->unsupportedNames = true; continue; }
        const wchar_t state = x == '?' ? L'?' : x == 'U' || y == 'U' || (x == 'A' && y == 'A') || (x == 'D' && y == 'D') ? L'U' : y != ' ' ? y : x;
        if (state == L'?') ++result->untracked; else ++result->changed;
        ResourceId path = (result->root / std::string_view(entry.path)).lexically_normal();
        if (result->entries.size() < maxTreeNodes) result->entries.push_back({path, state, entry.staged(), entry.changed(), x, y, entry.previousPath});
        else result->truncated = true;
    }
    return result;
}
std::shared_ptr<GitWorkspace> readGitWorkspace(ProjectProvider& provider, const ResourceId& directory, const std::atomic<bool>* cancelled, const GitRepositoryScan* cached) {
    auto result = std::make_shared<GitWorkspace>();
    result->scan = cached ? *cached : provider.gitRepositories(directory, [cancelled] { return cancelled && *cancelled; });
    const auto& scan = result->scan;
    result->warning = wide(scan.error); result->truncated = scan.truncated;
    // Only .git candidates in the opened folder belong to this workspace.
    // Running Git in the folder itself can resolve an ancestor outside it.
    for (const auto& candidate : scan.roots) {
        if (cancelled && *cancelled) return result;
        if (std::any_of(result->roots.begin(), result->roots.end(), [&](const ResourceId& root) { return pathKey(root) == pathKey(candidate); })) continue;
        if (result->repositories.size() >= 256) { result->truncated = true; break; }
        auto repo = readGit(provider, candidate, cancelled);
        if (repo->root.empty()) {
            if (repo->error.empty()) continue;
            repo->root = candidate;
        }
        if (std::any_of(result->roots.begin(), result->roots.end(), [&](const ResourceId& root) { return pathKey(root) == pathKey(repo->root); })) continue;
        // The opened folder always has its own CONTEXT button.
        if (pathKey(repo->root) != pathKey(directory) && directory.contains(repo->root))
            repo->context = provider.listDirectory(repo->root / std::wstring(contextFolderName)).error.empty();
        result->roots.push_back(repo->root); result->repositories.push_back(std::move(repo));
    }
    if (!result->repositories.empty()) result->error = result->repositories.size() == 1 ? result->repositories.front()->error : std::wstring{};
    else if (result->error.empty()) result->error = result->warning;
    std::sort(result->repositories.begin(), result->repositories.end(), [](const auto& a, const auto& b) { return pathKey(a->root) < pathKey(b->root); });
    size_t remainingEntries = maxTreeNodes;
    for (const auto& repo : result->repositories) {
        // A nested worktree supplies its own untracked files. Keep tracked
        // entries in the parent, including submodule pointer changes.
        auto& entries = repo->entries;
        entries.erase(std::remove_if(entries.begin(), entries.end(), [&](const GitEntry& entry) {
            if (entry.state != L'?' || pathKey(gitRepositoryFor(result->roots, entry.path)) == pathKey(repo->root)) return false;
            --repo->untracked; return true;
        }), entries.end());
        result->changed += repo->changed; result->untracked += repo->untracked;
        if (entries.size() > remainingEntries) { entries.resize(remainingEntries); repo->truncated = true; }
        remainingEntries -= entries.size();
        result->truncated = result->truncated || repo->truncated;
        result->unsupportedNames = result->unsupportedNames || repo->unsupportedNames;
        for (const auto& entry : entries) {
            auto mark = [&](ResourceId path) {
                while (!path.empty()) {
                    auto found = result->states.find(pathKey(path));
                    if (found != result->states.end()) { if (entry.state == L'U') found->second = entry.state; }
                    else if (result->states.size() < maxTreeNodes) result->states[pathKey(path)] = entry.state;
                    else result->truncated = true;
                    if (path == directory || path == path.root_path() || (path == repo->root && !directory.contains(path))) break;
                    path = path.parent_path();
                }
            };
            mark(entry.path);
            if (!entry.previousPath.empty()) mark(repo->root / std::string_view(entry.previousPath));
        }
    }
    return result;
}
}

class ProjectRuntime::Impl {
    friend class ProjectRuntime;
public:
    explicit Impl(StatusBar& statusBar) : statusBar_(statusBar) {}
    bool key(const MSG& message);
private:
    static LRESULT CALLBACK procedure(HWND, UINT, WPARAM, LPARAM);
    LRESULT handle(UINT, WPARAM, LPARAM);
    void create();
    void dpi(UINT value);
    void layout(bool revealTab = true);
    void paint();
    void selectSidebar(Sidebar sidebar, bool toggle = false, const std::optional<std::wstring>& seed = {});
    // EXPLORER and CONTEXT share one tree; CONTEXT shows only .context's subtree.
    bool explorerSidebar() const { return activeSidebar_ == Sidebar::Explorer || activeSidebar_ == Sidebar::Context; }
    // The selected CONTEXT button's folder: the project root or a repository root.
    const ResourceId& contextOwner() const;
    ResourceId contextFolder() const { return contextOwner() / std::wstring(contextFolderName); }
    // Finds the selected .context item. A nested one may need its unloaded
    // ancestors loaded first; that ancestor is returned through pending.
    TreeItem findContextFolder(TreeItem* pending = nullptr) const;
    bool inContextFolder(TreeItem item) const;
    // Returns true when the tree window's visibility changed.
    bool syncContextTree();
    RECT collapseButton() const;
    void collapseSidebar();
    RECT moreButton() const;
    void moreMenu();
    void setGitView(bool tree);
    void updateGitFiles();
    std::wstring gitVisibilityPrefix(const ResourceId& root, GitDiffKind kind, const std::string& revision = {}) const;
    std::wstring gitVisibilityPath(TreeItem item) const;
    void refreshAllChanges();
    void openGitFile(TreeItem item, bool diff = true);
    void openWorkingFile(const ResourceId& path);
    SourceNode* sourceNode(TreeItem item) const;
    void updateCommitFiles(TreeItem item);
    void clearHistoryChildren(TreeItem item);
    void sortHistory(TreeItem item);
    void stageGitChanges(TreeItem item, bool all = false);
    void discardGitChanges(TreeItem item, bool all = false);
    void stashGitChanges(TreeItem item);
    void commitGitChanges(const ResourceId& root, std::wstring message, bool amend);
    void openGitDiff(const ResourceId& path, GitDiffKind kind, std::string revision = {}, bool allChanges = false, ResourceId root = {}, bool fullContext = false);
    std::wstring repositoryLabel(const ResourceId& root) const;
    void refreshBranches();
    void chooseComparison(TreeItem item, std::optional<QuickOpenItem> source = {});
    void chooseFileComparison();
    void clearComparison(TreeItem item);
    void requestComparison(TreeItem item, bool open = true);
    void requestHistory(TreeItem item, bool more = false);
    void openHistory(TreeItem item);
    HistoryNode* historyNode(TreeItem item) const;
    TreeItem insertHistory(TreeItem parent, std::wstring text, HistoryNode node, bool expandable, COLORREF color = foreground);
    void chooseFolder();
    void openFolder(ResourceId path);
    ProjectSession saveSession();
    void restoreProject(const ProjectSession& state);
    void forgetExpanded(const ResourceId& path);
    // expand=false only loads the children, for CONTEXT's path to a nested .context.
    void requestDirectory(TreeItem item, bool expand = true);
    void applyDirectory(TreeItem item, Node* node, const DirectoryResult& result);
    void revealActiveFile();
    void revealPendingFile();
    TreeItem insert(TreeItem parent, const Entry& entry);
    Node* node(TreeItem item) const;
    void updateLabel(TreeItem item);
    bool canCreateItem(TreeItem item) const;
    void newFile();
    void createItem(TreeItem parent, const std::wstring& name, bool directory);
    void renameFile(TreeItem item, const std::wstring& name);
    void deleteItems(const std::vector<TreeItem>& items);
    void copyItems(const std::vector<TreeItem>& items, bool cut);
    void pasteFiles(TreeItem item);
    void pasteFiles(TreeItem item, ExplorerClipboard clipboard);
    void moveItems(const std::vector<TreeItem>& items, TreeItem parent);
    void executeExplorerBatch(std::vector<ExplorerEdit> edits, std::vector<ResourceId> copies = {}, ExplorerClipboard clipboard = {});
    void applyExplorerBatch(const std::vector<ExplorerEdit>& edits, bool redo);
    bool canMoveFile(TreeItem item, TreeItem parent) const;
    void relocateFile(TreeItem item, const ResourceId& destination, TreeItem parent = 0);
    void applyRelocation(const ResourceId& source, const ResourceId& destination, bool refreshView = true);
    bool canReplayExplorer(bool redo) const;
    void replayExplorer(bool redo);
    void recordExplorer(ExplorerEdit edit);
    void recordCreation(const ResourceId& path, const ResourceId& selection = {});
    void discardBackups(std::vector<ResourceId> paths);
    void stopExplorerHistory(ShutdownProgress* progress = nullptr);
    bool canPasteImage(TreeItem item) const;
    void pasteImage(TreeItem item);
    wchar_t stateFor(const ResourceId& path) const;
    void openFile(const ResourceId& path, bool diff = false, bool revealExplorer = true);
    bool hoverFileDrop(POINT screen);
    void dropFiles(const std::vector<std::wstring>& files);
    void openDroppedFiles(const std::vector<ResourceId>& paths, int group);
    void recordEditorNavigation();
    void openContentResult(const ContentMatch& match, const ContentSearchOptions& options);
    void applyContentResult(size_t index);
    void openWithDefaultApp(ResourceId path);
    void revealInFileExplorer(ResourceId path);
    void saveTab();
    std::shared_ptr<EditBuffer> shareBuffer(const ResourceId& path, std::shared_ptr<EditBuffer> loaded = {});
    bool saveFile(size_t index, bool wait = false);
    // Esc in a file that can be shown as text or binary reloads it in the other view.
    bool toggleBinaryView(int group);
    bool saveWindow(const std::shared_ptr<EditBuffer>& buffer, const ResourceId& path, bool wait);
    // Drops a large file's line count, e.g. after saving moved its lines.
    void recountFileLines(const ResourceId& path, uint64_t fileBytes);
    bool confirmTab(size_t index);
    void selectTab(size_t index);
    void closeTab(size_t index);
    void closeTabs(const std::vector<size_t>& indices);
    void toggleTabPin(size_t index);
    void tabMenu(POINT screen);
    void loadTab(bool preserve = false, int group = -1, bool revealExplorer = true);
    void loadFileWindow(int group, uint64_t offset);
    // Counts the newlines of a large file in the background so its windows
    // show exact line numbers. Appends extend the previous count.
    void countFileLines(const ResourceId& path, uint64_t fileBytes);
    void publishLineIndex(const ResourceId& path);
    void refreshEditorGit(int group);
    void updateTabs(bool reveal = true);
    bool tabVisible(size_t index) const;
    bool tabOverflow() const { return editorGroups_[focusedGroup_].overflow(); }
    RECT tabBounds(size_t index) const;
    bool htmlTab(int group) const;
    bool csvTab(int group) const;
    // A single CSV file's diff, which adds a Table mode after Split and Inline.
    bool csvDiffTab(int group) const;
    int editorModeCount(int group) const { return csvDiffTab(group) ? 3 : 2; }
    RECT editorModeButton(int group, int mode) const;
    bool selectEditorMode(POINT point);
    // Diff options are shared by every editor group while the app runs.
    DiffViewOptions diffOptions_;
    void setDiffOptions(const DiffViewOptions& options);
    bool selectDiffControl(POINT point);
    // Opens Source Control and selects the file a diff shows one at a time,
    // keeping the focus in the editor.
    void revealDiffFile(int group);
    int diffControlsWidth(int group, std::vector<std::pair<DiffControl, int>>& controls) const;
    size_t tabAt(POINT point) const;
    std::optional<TabDrop> tabDropAt(POINT point) const;
    void updateTabDrag(POINT point);
    void scrollTabDrag();
    void endTabDrag(bool drop = false);
    ResourceId selectedPath() const { return activeTab_ >= tabs_.size() ? ResourceId{} : tabs_[activeTab_].path; }
    void showDiff();
    void refresh(bool force = true);
    void refreshGit(bool rescan = false);
    void watch();
    void armWatch();
    void pollWatch();
    void stopWatch(ShutdownProgress* progress = nullptr);
    void status(std::wstring message);
    void updateStatusBar();
    void toggleTerminal();
    HWND window_ = nullptr, tree_ = nullptr, gitTree_ = nullptr, explorerButton_ = nullptr, searchButton_ = nullptr, tooltips_ = nullptr;
    HINSTANCE instance_ = nullptr;
    Tree explorer_, changes_;
    // The tab bar repaints for each docked terminal's AI spinner frame, also
    // in the middle of an editor scroll. Present without waiting for vertical
    // sync, so the two windows do not wait for a refresh one after the other.
    Renderer renderer_{D2D1_PRESENT_OPTIONS_IMMEDIATELY};
    StatusBar& statusBar_;
    bool statusDirty_ = true;
    size_t partialFolders_ = 0;
    std::optional<WatchUsage> watchUsage_;
    ActivityButton explorerActivity_, searchActivity_;
    // The .context folder item, and whether the tree currently shows only it.
    TreeItem contextRoot_ = 0;
    bool contextTree_ = false, contextLoading_ = false;
    // Each view keeps its own scroll position and selection in the shared tree.
    struct TreeView { int top = 0, left = 0; TreeItem selection = 0; };
    TreeView explorerView_;
    // CONTEXT views by .context path; contextKey_ is the one the tree shows.
    std::map<std::wstring, TreeView> contextViews_;
    std::wstring contextKey_;
    // One CONTEXT button for the project root, then one per repository with .context.
    std::vector<std::unique_ptr<ActivityButton>> contextActivities_;
    std::vector<ResourceId> contextOwners_;
    ResourceId contextOwner_;
    HWND contextButton() const;
    void syncContextActivities();
    void selectContext(size_t index);
    // One Source Control button per repository; each shows only its own repository.
    std::vector<std::unique_ptr<ActivityButton>> gitActivities_;
    ResourceId gitRepository_;
    const GitResult* selectedRepository() const;
    HWND gitButton() const;
    void resizeGitActivities(size_t count);
    void syncGitActivities();
    void selectGitRepository(size_t index);
    void updateCommitRepositories();
    void selectActivities();
    UINT dpi_ = 96;
    int sidebar_ = 245, terminalHeight_ = 260, splitter_ = 5;
    int activityWidth_ = 48, sidebarHeader_ = 34, gitHeader_ = 78;
    RECT activityRect_{}, sidebarRect_{}, sidebarSplitter_{};
    int dragging_ = 0, dragOffset_ = 0;
    bool terminalVisible_ = true;
    bool updatingGitFiles_ = false;
    bool collapsingSidebar_ = false, collapseHover_ = false, moreHover_ = false;
    bool renamePending_ = false;
    bool historyStopped_ = false;
    ExplorerHistory explorerHistory_;
    bool pastePending_ = false;
    bool createPending_ = false;
    bool gitStagePending_ = false;
    bool gitDiscardPending_ = false;
    bool gitStashPending_ = false;
    bool gitCommitPending_ = false;
    GitCommitPane gitCommit_;
    bool gitTreeView_ = true;
    uint64_t branchRequest_ = 0;
    bool branchesLoading_ = false, branchesLoaded_ = false, branchRepositories_ = false;
    std::wstring branchError_;
    std::set<std::wstring> collapsedGitPaths_;
    std::set<std::wstring> hiddenGitFiles_;
    Sidebar activeSidebar_ = Sidebar::Explorer;
    bool sidebarVisible_ = true;
    std::deque<Viewer> viewers_;
    int groupCount() const { return static_cast<int>(viewers_.size()); }
    void ensureGroup(int group);
    bool syncTerminalTabs();
    size_t terminalIndex(const std::string& id) const;
    std::wstring titleFor(const Tab& tab) const;
    size_t tabChanges(const Tab& tab) const;
    RECT tabBadge(const Tab& tab, const RECT& rect) const;
    HWND selectedWindow() const;
    void loadGroups(bool preserve = false);
    void pruneGroups();
    DockLayout dock_;
    DockGeometry dockGeometry_;
    int dockDragging_ = -1, hiddenDockGroup_ = -1;
    bool syncingTerminals_ = false;
    Viewer& viewer() { return viewers_[focusedGroup_]; }
    const Viewer& viewer() const { return viewers_[focusedGroup_]; }
    size_t groupTab(int group) const { for (size_t i = 0; i < tabs_.size(); ++i) if (tabs_[i].group == group && tabs_[i].displayed) return i; return tabs_.size(); }
    void normalizeGroups();
    int focusedGroup_ = 0, editorRatio_ = 500;
    std::deque<EditorGroup> editorGroups_;
    RECT editorRect_{};
    DropPreview dropPreview_, tabPreview_;
    TerminalPane terminal_;
    QuickOpen quickOpen_;
    QuickOpen comparePicker_;
    SearchPane searchPane_;
    std::unique_ptr<Worker> worker_, gitWorker_, diffWorker_, lineWorker_, spliceWorker_;
    uint64_t spliceSerial_ = 0;
    struct LineCount {
        ResourceId path;
        std::shared_ptr<const FileLineIndex> index;
        std::shared_ptr<std::atomic<bool>> cancel;
        uint64_t failedBytes = UINT64_MAX;
    };
    std::map<std::wstring, LineCount> lineCounts_;
    ProjectRuntime* owner_ = nullptr;
    std::optional<ProjectSession> initialState_;
    HWND lastFocus_ = nullptr;
    std::string focusedPane_ = "viewer";
    std::string pendingGitSelection_;
    int restoreExplorerTop_ = 0, restoreExplorerLeft_ = 0, restoreGitTop_ = 0, restoreGitLeft_ = 0;
    bool restoredScroll_ = false;
    ResourceId root_;
    std::map<std::wstring, ResourceId> expandedPaths_;
    ResourceId pendingTreeSelection_;
    ResourceId pendingExplorerFile_;
    std::map<std::wstring, ResourceId> pendingTreeSelections_;
    std::deque<bool> waitingForGit_;
    std::vector<Tab> tabs_;
    std::vector<std::weak_ptr<EditorNavigation>> navigationTabs_;
    bool restoringProject_ = true;
    std::vector<RECT> tabRects_;
    std::vector<size_t> visibleTabs_;
    size_t activeTab_ = 0, tabTools_ = 0;

    std::optional<TabDrag> tabDrag_;
    FileDropTarget* fileDropTarget_ = nullptr;
    int fileDropGroup_ = -1;
    TreeItem rootItem_ = 0;
    uint64_t generation_ = 0, nextId_ = 1;
    std::deque<uint64_t> serial_, editorGitSerial_;
    std::deque<PendingLoad> diffLoads_;
    std::map<uint64_t, TreeItem> nodes_;
    std::shared_ptr<GitWorkspace> git_;
    size_t gitChanges_ = 0;
    bool gitScanDirty_ = true;
    uint64_t gitScanRevision_ = 0;
    std::shared_ptr<ProjectProvider> provider_;
    std::shared_ptr<ProjectProvider> localProvider_ = createProjectProvider({});
    std::shared_ptr<ProjectProvider> fileProvider(const ResourceId& path) const { return path.wsl() ? provider_ : localProvider_; }
    bool connecting_ = false, connected_ = false, active_ = false;
    // The WSL project folder was found deleted by the last checkRoot.
    bool rootMissing_ = false, rootChecking_ = false;
    bool watchLimited_ = false;
    void connectRemote();
    std::wstring status_ = L"Ready  ·  Ctrl+O: open folder";
    std::wstring tabTip_, connectionError_;
    std::string wslUid_;
    Handle watchDirectory_, watchEvent_;
    OVERLAPPED watchOperation_{};
    alignas(DWORD) std::array<BYTE, 64 * 1024> watchBuffer_{};
    bool watchPending_ = false, dirty_ = false, fileDirty_ = false, filesDirty_ = false;
    ULONGLONG dirtySince_ = 0, lastEvent_ = 0;
};
void ProjectRuntime::Impl::create() {
    worker_ = std::make_unique<Worker>(window_);
    gitWorker_ = std::make_unique<Worker>(window_);
    // Diffs never wait behind repository scans, status or Explorer ignore
    // checks queued for the Changes list.
    diffWorker_ = std::make_unique<Worker>(window_);
    // Counting a multi-GB file must not delay opening or scrolling files.
    lineWorker_ = std::make_unique<Worker>(window_);
    // Saving a large file's window copies the whole file, which must not
    // hold up opening, scrolling or saving other files.
    spliceWorker_ = std::make_unique<Worker>(window_);
    explorer_.create(window_, instance_, L"Files", 1); tree_ = explorer_.window();
    changes_.create(window_, instance_, L"Source Control", 4); gitTree_ = changes_.window();
    gitCommit_.create(window_, instance_);
    gitCommit_.requested = [this](const ResourceId& root, const std::wstring& message, bool amend) { commitGitChanges(root, message, amend); };
    explorer_.multipleSelection = true;
    explorer_.selectionChanged = [this] { pendingTreeSelection_.clear(); pendingTreeSelections_.clear(); pendingExplorerFile_.clear(); };
    explorer_.activated = [this](TreeItem item) {
        pendingTreeSelection_.clear();
        pendingTreeSelections_.clear();
        pendingExplorerFile_.clear();
        // Explorer already selected the row; keep it under the pointer.
        if (const auto n = node(item); n && !n->directory) openFile(n->path, false, false);
    };
    explorer_.doubleClicked = [this](TreeItem item) {
        const auto n = node(item); if (!n || n->directory || n->path.empty()) return;
        explorer_.activated(item);
        tabs_[activeTab_].preview = false; updateTabs();
        if (owner_ && owner_->changed) owner_->changed();
    };
    explorer_.expanded = [this](TreeItem item, bool value) {
        const auto n = node(item); if (!n) return;
        if (value) { expandedPaths_[pathKey(n->path)] = n->path; n->expandRequested = true; if (!n->loaded) requestDirectory(item); }
        else { expandedPaths_.erase(pathKey(n->path)); n->expandRequested = false; pendingExplorerFile_.clear(); }
    };
    explorer_.removed = [this](uintptr_t data) { const auto n = reinterpret_cast<Node*>(data); if (n) { nodes_.erase(n->id); if (n->truncated) --partialFolders_; statusDirty_ = true; delete n; } };
    explorer_.creationParent = [this](TreeItem item) -> TreeItem {
        const auto n = node(item); if (!n || n->unsupported) return 0;
        return n->directory ? item : explorer_.item(item)->parent;
    };
    explorer_.canCreate = [this](TreeItem item) { return canCreateItem(item); };
    explorer_.createCommitted = [this](TreeItem item, const std::wstring& name, bool directory) { createItem(item, name, directory); };
    explorer_.canRename = [this](TreeItem item) { return item != rootItem_ && node(item) && !node(item)->unsupported && !renamePending_ && !pastePending_ && !createPending_ && !gitDiscardPending_ && !gitStashPending_ && !gitCommitPending_ && (!root_.wsl() || (connected_ && provider_->state() == ConnectionState::Ready)); };
    explorer_.renameRequested = [this](TreeItem item) { if (const auto n = node(item); n && item != rootItem_ && !renamePending_) explorer_.rename(item, n->path.filename().native()); };
    explorer_.renameCommitted = [this](TreeItem item, const std::wstring& name) { renameFile(item, name); };
    explorer_.canDelete = [this](TreeItem item) { const auto n = node(item); return explorer_.canRename(item) && !gitStagePending_ && n && root_.contains(n->path) && pathKey(n->path) != pathKey(root_); };
    explorer_.deleteRequested = [this](const std::vector<TreeItem>& items) { deleteItems(items); };
    explorer_.canCopy = [this](TreeItem item) {
        const auto n = node(item);
        return n && !n->unsupported && n->path.is_absolute() && !n->path.filename().empty() && root_.contains(n->path) &&
            !renamePending_ && !pastePending_ && !createPending_ && !gitStagePending_ && !gitDiscardPending_ && !gitStashPending_ && !gitCommitPending_ &&
            (!root_.wsl() || (connected_ && provider_->state() == ConnectionState::Ready));
    };
    explorer_.copyRequested = [this](const std::vector<TreeItem>& items, bool cut) { copyItems(items, cut); };
    explorer_.canPasteFiles = [this](TreeItem item) { return canPasteImage(item) && !gitStagePending_ && clipboardHasFiles(); };
    explorer_.pasteFilesRequested = [this](TreeItem item) { pasteFiles(item); };
    explorer_.canDrag = [this](TreeItem item) { return explorer_.canRename(item) && !gitStagePending_; };
    explorer_.canDrop = [this](TreeItem item, TreeItem parent) { return canMoveFile(item, parent); };
    explorer_.moveCommitted = [this](const std::vector<TreeItem>& items, TreeItem parent) { moveItems(items, parent); };
    explorer_.canDropFiles = [this](TreeItem item, const std::vector<std::wstring>& files) {
        if (!canCreateItem(item) || gitStagePending_ || files.empty()) return false;
        return std::all_of(files.begin(), files.end(), [&](const std::wstring& path) {
            return canPasteExplorerResource(explorerClipboardPath(path, root_), node(item)->path);
        });
    };
    explorer_.dropFilesRequested = [this](TreeItem item, const std::vector<std::wstring>& files) {
        if (!explorer_.canDropFiles(item, files)) return;
        ExplorerClipboard dropped;
        for (const auto& path : files) dropped.paths.push_back(explorerClipboardPath(path, root_));
        pasteFiles(item, std::move(dropped));
    };
    explorer_.canOpenWithDefaultApp = [this](TreeItem item) { const auto n = node(item); return n && !n->directory && !n->unsupported && !root_.wsl(); };
    explorer_.openWithDefaultAppRequested = [this](TreeItem item) { if (const auto n = node(item); n && !n->directory) openWithDefaultApp(n->path); };
    explorer_.canRevealInFileExplorer = [this](TreeItem item) { const auto n = node(item); return n && !n->unsupported; };
    explorer_.revealInFileExplorerRequested = [this](TreeItem item) { if (const auto n = node(item)) revealInFileExplorer(n->path); };
    explorer_.canPasteImage = [this](TreeItem item) { return canPasteImage(item) && clipboardHasImage(); };
    explorer_.pasteImageRequested = [this](TreeItem item) { pasteImage(item); };
    explorer_.canUndo = [this] { return canReplayExplorer(false); };
    explorer_.canRedo = [this] { return canReplayExplorer(true); };
    explorer_.undoRequested = [this] { replayExplorer(false); };
    explorer_.redoRequested = [this] { replayExplorer(true); };
    changes_.removed = [](uintptr_t data) { delete reinterpret_cast<HistoryNode*>(data); };
    changes_.activated = [this](TreeItem item) { if (sourceNode(item)) openGitFile(item); else openHistory(item); };
    changes_.activateOnClick = [this](TreeItem item) { const auto node = historyNode(item); return node && node->kind == HistoryKind::Compare; };
    changes_.hoverActionsOnly = true;
    changes_.hoverMessage = [this](TreeItem item) {
        const auto n = historyNode(item);
        return n && n->kind == HistoryKind::Commit ? n->message : std::wstring{};
    };
    changes_.actionLabel = [this](TreeItem item) {
        const auto source = sourceNode(item);
        if (!source) {
            const auto n = historyNode(item);
            return !n ? L"" : n->kind == HistoryKind::Commit || (n->kind == HistoryKind::Compare && n->loaded) ? L"Open All Changes" : n->kind == HistoryKind::File ? L"Open File" : L"";
        }
        const auto& node = *source;
        if (node.group) return changes_.child(item) ? L"Open All Changes" : L"";
        return node.directory ? L"" : node.staged ? L"Unstage Changes" : L"Stage Changes";
    };
    changes_.actionIcon = [this](TreeItem item) {
        const auto source = sourceNode(item);
        if (!source) { const auto n = historyNode(item); return n && n->kind == HistoryKind::File ? Renderer::Icon::OpenFile : Renderer::Icon::OpenAllChanges; }
        if (source->group) return Renderer::Icon::OpenAllChanges;
        return source->staged ? Renderer::Icon::UnstageChanges : Renderer::Icon::StageChanges;
    };
    changes_.actionClicked = [this](TreeItem item) {
        const auto source = sourceNode(item);
        if (!source) {
            const auto n = historyNode(item);
            if (n && n->kind == HistoryKind::Commit) openGitDiff(n->root, GitDiffKind::Commit, n->revision, true, n->root);
            else if (n && n->kind == HistoryKind::Compare && n->loaded) openGitDiff(n->root, GitDiffKind::Compare, n->revision, true, n->root);
            else if (n && n->kind == HistoryKind::File) openWorkingFile(n->path);
            return;
        }
        if (!git_) return;
        if (source->group) { const auto root = git_->repositories[source->repository]->root; openGitDiff(root, source->staged ? GitDiffKind::Staged : GitDiffKind::Changes, {}, true, root); }
        else stageGitChanges(item);
    };
    changes_.primaryActionOnLeft = [this](TreeItem item) { const auto node = historyNode(item); return node && node->kind == HistoryKind::Compare; };
    changes_.secondaryActionLabel = [this](TreeItem item) {
        const auto source = sourceNode(item);
        if (!source) {
            const auto n = historyNode(item);
            return n && n->kind == HistoryKind::Compare && n->comparison ? L"Clear Comparison" :
                n && n->kind == HistoryKind::File && n->diffKind == GitDiffKind::Commit ? L"Open Revision" : L"";
        }
        const auto& node = *source;
        if (node.group) return changes_.child(item) ? node.staged ? L"Unstage All Changes" : L"Stage All Changes" : L"";
        return node.directory ? L"" : node.staged ? L"Open File" : L"Discard Changes";
    };
    changes_.secondaryActionIcon = [this](TreeItem item) {
        const auto source = sourceNode(item);
        if (!source) { const auto n = historyNode(item); return n && n->kind == HistoryKind::Compare ? Renderer::Icon::Close : Renderer::Icon::OpenRevision; }
        if (source && !source->group) return source->staged ? Renderer::Icon::OpenFile : Renderer::Icon::DiscardChanges;
        return source && source->staged ? Renderer::Icon::UnstageChanges : Renderer::Icon::StageChanges;
    };
    changes_.secondaryActionClicked = [this](TreeItem item) {
        const auto source = sourceNode(item);
        if (!source) {
            if (const auto n = historyNode(item); n && n->kind == HistoryKind::Compare) clearComparison(item);
            else if (n && n->kind == HistoryKind::File && n->diffKind == GitDiffKind::Commit)
                openGitDiff(n->path, GitDiffKind::Commit, n->revision, false, n->root, true);
            return;
        }
        if (source->group) stageGitChanges(item, true);
        else if (source->staged) openGitFile(item, false);
        else discardGitChanges(item);
    };
    changes_.tertiaryActionLabel = [this](TreeItem item) {
        const auto source = sourceNode(item);
        if (!source) return L"";
        const auto& node = *source;
        if (node.group) return changes_.child(item) ? node.staged ? L"Stash Staged Changes" : L"Discard All Changes" : L"";
        return !node.directory && !node.staged ? L"Open File" : L"";
    };
    changes_.tertiaryActionIcon = [this](TreeItem item) {
        const auto source = sourceNode(item);
        if (source && !source->group) return Renderer::Icon::OpenFile;
        return source && source->staged ? Renderer::Icon::StashChanges : Renderer::Icon::DiscardChanges;
    };
    changes_.tertiaryActionClicked = [this](TreeItem item) {
        const auto source = sourceNode(item);
        if (!source) return;
        if (!source->group) openGitFile(item, false);
        else if (source->staged) stashGitChanges(item);
        else discardGitChanges(item, true);
    };
    changes_.quaternaryActionLabel = [this](TreeItem item) {
        const auto path = gitVisibilityPath(item);
        if (!path.empty()) return hiddenGitFiles_.count(path) ? L"Show in All Changes" : L"Hide from All Changes";
        const auto source = sourceNode(item);
        if (!source) return L"";
        const auto& node = *source;
        return node.group && !node.staged && changes_.child(item) ? L"Stash Unstaged Changes" : L"";
    };
    changes_.quaternaryActionIcon = [this](TreeItem item) {
        const auto path = gitVisibilityPath(item);
        return path.empty() ? Renderer::Icon::StashChanges : hiddenGitFiles_.count(path) ? Renderer::Icon::EyeClosed : Renderer::Icon::Eye;
    };
    changes_.quaternaryActionClicked = [this](TreeItem item) {
        const auto path = gitVisibilityPath(item);
        if (path.empty()) { stashGitChanges(item); return; }
        if (!hiddenGitFiles_.erase(path)) hiddenGitFiles_.insert(path);
        refreshAllChanges();
    };
    changes_.dimmed = [this](TreeItem item) { return hiddenGitFiles_.count(gitVisibilityPath(item)) != 0; };
    changes_.expanded = [this](TreeItem item, bool value) {
        const auto source = sourceNode(item);
        if (!source) {
            const auto n = historyNode(item);
            if (n && (n->kind == HistoryKind::Repository || n->kind == HistoryKind::Branch)) {
                const auto path = n->kind == HistoryKind::Repository ? L"repository:" + pathKey(n->root) + L"\n" :
                    L"branch:" + pathKey(n->root) + L"\n" + wide(n->ref);
                if (value) collapsedGitPaths_.erase(path);
                else if (collapsedGitPaths_.size() < maxTreeNodes) collapsedGitPaths_.insert(path);
            }
            if (n && n->kind == HistoryKind::Directory) {
                const auto path = gitVisibilityPrefix(n->root, n->diffKind, n->revision) + n->path.lexically_relative(n->root).generic_wstring();
                const bool changed = value ? collapsedGitPaths_.erase(path) != 0 : collapsedGitPaths_.insert(path).second;
                if (changed) refreshAllChanges();
            }
            if (value) requestHistory(item);
            return;
        }
        if (updatingGitFiles_) return;
        const auto& path = source->path;
        if (value) collapsedGitPaths_.erase(path);
        else if (collapsedGitPaths_.size() < maxTreeNodes) collapsedGitPaths_.insert(path);
        if (source->directory && !source->group) refreshAllChanges();
    };
    explorerActivity_.create(window_, instance_, L"Explorer", explorerCommand, Renderer::Icon::Explorer); explorerButton_ = explorerActivity_.window();
    searchActivity_.create(window_, instance_, L"Search", searchCommand, Renderer::Icon::Search); searchButton_ = searchActivity_.window();
    explorerActivity_.clicked = [this] { selectSidebar(Sidebar::Explorer, true); };
    searchActivity_.clicked = [this] { selectSidebar(Sidebar::Search, true); };
    explorerActivity_.select(true);
    tooltips_ = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr, WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, window_, nullptr, instance_, nullptr);
    for (const auto button : {explorerButton_, searchButton_}) {
        TOOLINFOW tip{}; tip.cbSize = sizeof(tip); tip.uFlags = TTF_IDISHWND | TTF_SUBCLASS; tip.hwnd = window_; tip.uId = reinterpret_cast<UINT_PTR>(button);
        tip.lpszText = const_cast<wchar_t*>(button == explorerButton_ ? L"Explorer (Ctrl+Shift+E)" : L"Search (Ctrl+Shift+F)");
        SendMessageW(tooltips_, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&tip));
    }
    syncContextActivities();
    resizeGitActivities(1);
    TOOLINFOW collapseTip{}; collapseTip.cbSize = sizeof(collapseTip); collapseTip.uFlags = TTF_SUBCLASS;
    collapseTip.hwnd = window_; collapseTip.uId = 50; collapseTip.lpszText = const_cast<wchar_t*>(L"Collapse All");
    SendMessageW(tooltips_, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&collapseTip));
    TOOLINFOW moreTip{}; moreTip.cbSize = sizeof(moreTip); moreTip.uFlags = TTF_SUBCLASS;
    moreTip.hwnd = window_; moreTip.uId = 51; moreTip.lpszText = const_cast<wchar_t*>(L"More Actions...");
    SendMessageW(tooltips_, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&moreTip));
    ensureGroup(1);
    terminal_.create(window_, instance_, true);
    terminal_.dockChanged = [this] { PostMessageW(window_, WM_APP + 15, 0, 0); };
    dropPreview_.create(window_, instance_);
    tabPreview_.create(window_, instance_, true);
    terminal_.changed = [this] { PostMessageW(window_, WM_APP + 15, 0, 0); if (owner_ && owner_->changed) owner_->changed(); };
    terminal_.activated = [this](const std::string& id) {
        if (syncingTerminals_ || restoringProject_) return;
        saveTab(); const bool changed = syncTerminalTabs();
        if (changed) pruneGroups();
        const auto found = std::find_if(tabs_.begin(), tabs_.end(), [&](const Tab& t) { return t.terminalId == id; });
        if (found != tabs_.end()) selectTab(static_cast<size_t>(found - tabs_.begin()));
        if (changed) loadGroups();
        if (active_ && !restoringProject_ && owner_ && owner_->activated) owner_->activated({0, {}, id});
    };
    terminal_.error = [this](const std::string& key, const std::wstring& title, const std::wstring& message) {
        if (owner_ && owner_->error) owner_->error(key, title, root_.native() + L"\n\n" + message);
    };
    quickOpen_.create(window_, instance_);
    comparePicker_.create(window_, instance_, QuickOpenMode::Picker);
    quickOpen_.updated = [this] { statusDirty_ = true; };
    quickOpen_.opened = [this](const ResourceId& path) { openFile(path); SetFocus(selectedWindow()); };
    quickOpen_.commanded = [this](const QuickOpenItem& command) { if (command.id == "compare-active-file") chooseFileComparison(); };
    searchPane_.create(window_, instance_);
    searchPane_.opened = [this](const ContentMatch& match, const ContentSearchOptions& options) { openContentResult(match, options); };
    searchPane_.exit = [this] { SetFocus(selectedWindow()); };
    searchPane_.changed = [this] { if (owner_ && owner_->changed) owner_->changed(); };
    searchPane_.overlays = [this] {
        std::vector<SearchOverlay> result; std::set<std::string> seen;
        // A large file's window is not the file's text; search the file itself.
        for (const auto& tab : tabs_) if (tab.buffer && !tab.buffer->window && tab.buffer->dirty() && root_.contains(tab.path) && seen.insert(tab.path.key()).second)
            result.push_back({tab.path.lexically_relative(root_).generic_u8string(), tab.buffer});
        return result;
    };
    // Each underlying pane must clip the palette when repainting beneath it.
    for (const auto pane : {tree_, gitTree_, searchPane_.window(), viewers_[0].window(), viewers_[1].window(), terminal_.container(), explorerButton_, searchButton_})
        SetWindowLongPtrW(pane, GWL_STYLE, GetWindowLongPtrW(pane, GWL_STYLE) | WS_CLIPSIBLINGS);
    const BOOL dark = TRUE; DwmSetWindowAttribute(window_, 20, &dark, sizeof(dark));
    dpi(GetDpiForWindow(window_));
    auto* target = new FileDropTarget(
        [this](POINT screen, const std::vector<std::wstring>&) { return hoverFileDrop(screen); },
        [this] { fileDropGroup_ = -1; },
        [this](const std::vector<std::wstring>& files) { dropFiles(files); });
    const auto result = RegisterDragDrop(window_, target);
    if (FAILED(result)) { target->Release(); throw std::runtime_error("Cannot register editor file drops (HRESULT " + std::to_string(static_cast<unsigned long>(result)) + ")."); }
    fileDropTarget_ = target;
    for (auto& view : viewers_) view.setFileDropTarget(fileDropTarget_);
}
void ProjectRuntime::Impl::ensureGroup(int target) {
    while (groupCount() <= target) {
        const int group = groupCount();
        viewers_.emplace_back(); editorGroups_.emplace_back();
        waitingForGit_.push_back(false); serial_.push_back(0); editorGitSerial_.push_back(0); diffLoads_.emplace_back();
        auto& view = viewers_[group]; view.create(window_, instance_); view.setDpi(dpi_);
        view.setFileDropTarget(fileDropTarget_);
        if (group) view.setDiffLayout(viewers_[0].diffInline());
        view.setDiffOptions(diffOptions_);
        SetWindowLongPtrW(view.window(), GWL_STYLE, GetWindowLongPtrW(view.window(), GWL_STYLE) | WS_CLIPSIBLINGS);
        view.changed = [this, group] {
            saveTab();
            for (int other = 0; other < groupCount(); ++other)
                if (other != group && viewers_[other].buffer() && viewers_[other].buffer() == viewers_[group].buffer()) viewers_[other].refreshBuffer();
            updateTabs(false); if (owner_ && owner_->changed) owner_->changed();
        };
        view.save = [this, group] { saveFile(groupTab(group)); };
        view.escaped = [this, group] { return toggleBinaryView(group); };
        view.tailRequested = [this, group] { loadTab(true, group); };
        view.fileWindowRequested = [this, group](uint64_t offset) { loadFileWindow(group, offset); };
        view.diffLayoutChanged = [this, group] {
            for (int other = 0; other < groupCount(); ++other)
                if (other != group) viewers_[other].setDiffLayout(viewers_[group].diffInline());
            updateTabs(false); if (owner_ && owner_->changed) owner_->changed();
        };
        view.statusChanged = [this] { statusDirty_ = true; InvalidateRect(window_, nullptr, FALSE); };
        view.diffFileChanged = [this, group] { revealDiffFile(group); };
        view.focused = [this, group] {
            const bool changed = focusedGroup_ != group;
            focusedGroup_ = group; activeTab_ = groupTab(group);
            if (changed) revealActiveFile();
            updateTabs(false);
            recordEditorNavigation();
        };
    }
}
size_t ProjectRuntime::Impl::terminalIndex(const std::string& id) const {
    for (size_t i = 0; i < terminal_.dockCount(); ++i) if (terminal_.dockConfiguration(i).id == id) return i;
    return terminal_.dockCount();
}
std::wstring ProjectRuntime::Impl::titleFor(const Tab& tab) const {
    if (tab.terminalId.empty()) return tabTitle(tab);
    const auto index = terminalIndex(tab.terminalId);
    return index < terminal_.dockCount() ? terminal_.dockTitle(index) : L"Terminal";
}
size_t ProjectRuntime::Impl::tabChanges(const Tab& tab) const {
    if (!git_ || !tab.allChanges || !tab.comparePath.empty() || (tab.diffKind != GitDiffKind::Changes && tab.diffKind != GitDiffKind::Staged)) return 0;
    const auto root = pathKey(tab.gitRoot.empty() ? tab.path : tab.gitRoot);
    for (const auto& repo : git_->repositories) if (pathKey(repo->root) == root && repo->error.empty())
        return static_cast<size_t>(std::count_if(repo->entries.begin(), repo->entries.end(),
            [&](const GitEntry& entry) { return tab.diffKind == GitDiffKind::Staged ? entry.staged : entry.changed; }));
    return 0;
}
// The same pill as the Source Control badge; empty when there is no count.
RECT ProjectRuntime::Impl::tabBadge(const Tab& tab, const RECT& rect) const {
    const auto scaled = [this](int v) { return MulDiv(v, dpi_, 96); };
    const auto changes = tabChanges(tab);
    if (!changes) return {rect.right - scaled(40), rect.top, rect.right - scaled(40), rect.top};
    const int height = scaled(18), width = std::max(height, renderer_.textWidth(std::to_wstring(changes)) + scaled(8));
    const int top = (rect.top + rect.bottom - height) / 2;
    return {rect.right - scaled(40) - width, top, rect.right - scaled(40), top + height};
}
HWND ProjectRuntime::Impl::selectedWindow() const {
    const auto index = groupTab(focusedGroup_);
    if (index < tabs_.size() && !tabs_[index].terminalId.empty()) {
        const auto terminal = terminalIndex(tabs_[index].terminalId);
        if (terminal < terminal_.dockCount()) return terminal_.dockWindow(terminal);
    }
    return viewer().window();
}
bool ProjectRuntime::Impl::syncTerminalTabs() {
    bool changed = false;
    const auto selected = activeTab_ < tabs_.size() ? tabKey(tabs_[activeTab_]) : std::wstring{};
    tabs_.erase(std::remove_if(tabs_.begin(), tabs_.end(), [this, &changed](const Tab& tab) {
        const bool removed = !tab.terminalId.empty() && terminalIndex(tab.terminalId) == terminal_.dockCount();
        changed = changed || removed; return removed;
    }), tabs_.end());
    for (size_t i = 0; i < terminal_.dockCount(); ++i) {
        const auto& config = terminal_.dockConfiguration(i);
        const auto found = std::find_if(tabs_.begin(), tabs_.end(), [&](const Tab& tab) { return tab.terminalId == config.id; });
        if (found == tabs_.end()) {
            changed = true;
            Tab tab; tab.terminalId = config.id; tab.group = config.group; tab.displayed = config.displayed; tab.pinned = config.pinned;
            if (!dock_.pane(tab.group)) tab.group = focusedGroup_;
            tabs_.push_back(std::move(tab));
        }
    }
    const auto found = std::find_if(tabs_.begin(), tabs_.end(), [&](const Tab& t) { return tabKey(t) == selected; });
    activeTab_ = found == tabs_.end() ? 0 : static_cast<size_t>(found - tabs_.begin());
    return changed;
}
void ProjectRuntime::Impl::loadGroups(bool preserve) {
    for (int group = 0; group < groupCount(); ++group) if (dock_.pane(group)) loadTab(preserve, group);
}
void ProjectRuntime::Impl::pruneGroups() {
    std::vector<int> occupied;
    for (const auto& tab : tabs_) occupied.push_back(tab.group);
    dock_.retain(occupied);
    for (int group = 0; group < groupCount(); ++group) if (!dock_.pane(group)) {
        ++serial_[group]; waitingForGit_[group] = false; viewers_[group].message(L"");
    }
}
void ProjectRuntime::Impl::dpi(UINT value) {
    dpi_ = value; renderer_.setDpi(dpi_);
    explorer_.setDpi(dpi_); changes_.setDpi(dpi_, 28);
    explorerActivity_.setDpi(dpi_); for (auto& button : contextActivities_) button->setDpi(dpi_); searchActivity_.setDpi(dpi_); for (auto& button : gitActivities_) button->setDpi(dpi_); searchPane_.setDpi(dpi_);
    splitter_ = MulDiv(5, dpi_, 96);
    activityWidth_ = MulDiv(48, dpi_, 96); sidebarHeader_ = MulDiv(34, dpi_, 96); gitHeader_ = MulDiv(78, dpi_, 96);
    gitCommit_.setDpi(dpi_);
    for (auto& view : viewers_) view.setDpi(dpi_);
    terminal_.setDpi(dpi_); quickOpen_.setDpi(dpi_); comparePicker_.setDpi(dpi_); layout();
}
void ProjectRuntime::Impl::layout(bool revealTab) {
    if (!tree_) return;
    syncContextTree();
    RECT r{}; GetClientRect(window_, &r);
    const int width = static_cast<int>(r.right), height = static_cast<int>(r.bottom);
    const int side = sidebarVisible_ ? std::clamp(MulDiv(sidebar_, dpi_, 96), MulDiv(130, dpi_, 96), std::max(MulDiv(130, dpi_, 96), width - activityWidth_ - splitter_ - MulDiv(250, dpi_, 96))) : 0;
    const int sidebarSplitter = sidebarVisible_ ? splitter_ : 0;
    const int activityLeft = sidebarOnRight ? width - activityWidth_ : 0;
    const int sidebarLeft = sidebarOnRight ? activityLeft - side : activityWidth_;
    const int editorLeft = sidebarOnRight ? 0 : sidebarLeft + side + sidebarSplitter;
    const int editorRight = sidebarOnRight ? sidebarLeft - sidebarSplitter : width;
    const int content = height;
    activityRect_ = {activityLeft, 0, activityLeft + activityWidth_, content};
    sidebarRect_ = {sidebarLeft, 0, sidebarLeft + side, content};
    TOOLINFOW collapseTip{}; collapseTip.cbSize = sizeof(collapseTip); collapseTip.hwnd = window_; collapseTip.uId = 50;
    collapseTip.rect = collapseButton();
    SendMessageW(tooltips_, TTM_NEWTOOLRECTW, 0, reinterpret_cast<LPARAM>(&collapseTip));
    POINT pointer{}; GetCursorPos(&pointer); ScreenToClient(window_, &pointer);
    collapseHover_ = PtInRect(&collapseTip.rect, pointer) != FALSE;
    TOOLINFOW moreTip{}; moreTip.cbSize = sizeof(moreTip); moreTip.hwnd = window_; moreTip.uId = 51;
    moreTip.rect = moreButton();
    SendMessageW(tooltips_, TTM_NEWTOOLRECTW, 0, reinterpret_cast<LPARAM>(&moreTip));
    moreHover_ = PtInRect(&moreTip.rect, pointer) != FALSE;
    sidebarSplitter_ = sidebarOnRight ? RECT{editorRight, 0, sidebarLeft, content} : RECT{sidebarRect_.right, 0, editorLeft, content};
    const int gitTop = sidebarHeader_ + gitHeader_;
    const bool showExplorer = sidebarVisible_ && (activeSidebar_ == Sidebar::Explorer || (activeSidebar_ == Sidebar::Context && contextRoot_)) && !root_.empty();
    const bool showGitFiles = sidebarVisible_ && activeSidebar_ == Sidebar::Git && changes_.child();
    normalizeGroups();
    if (revealTab && !dockGeometry_.panes.empty() && std::none_of(dockGeometry_.panes.begin(), dockGeometry_.panes.end(), [this](const DockPlacement& pane) { return pane.group == focusedGroup_; })) terminalVisible_ = true;
    editorRect_ = {editorLeft, 0, std::max(editorLeft, editorRight), content};
    dockGeometry_ = dock_.arrange({editorRect_.left, 0, editorRect_.right, content}, splitter_, terminalVisible_);
    if (std::none_of(dockGeometry_.panes.begin(), dockGeometry_.panes.end(), [this](const DockPlacement& pane) { return pane.group == focusedGroup_; }) && !dockGeometry_.panes.empty()) {
        focusedGroup_ = dockGeometry_.panes.front().group; activeTab_ = groupTab(focusedGroup_);
    }
    const int rowHeight = MulDiv(34, dpi_, 96);
    tabRects_.assign(tabs_.size(), RECT{});
    for (auto& pane : editorGroups_) {
        pane.tabs = {}; pane.body = {}; pane.tools = {}; pane.add = {}; pane.dropdown = {}; pane.paging = {}; pane.diffTools = {}; pane.diffControls.clear();
        pane.indices.clear(); pane.starts.clear(); pane.rows = 0;
    }
    for (const auto& placement : dockGeometry_.panes) {
        const int group = placement.group;
        auto& pane = editorGroups_[group];
        const auto area = placement.rect;
        const int start = area.left, edge = area.right;
        const size_t maxRows = static_cast<size_t>(std::max(1, (area.bottom - area.top - MulDiv(60, dpi_, 96)) / rowHeight));
        for (size_t i = 0; i < tabs_.size(); ++i) if (tabs_[i].group == group) pane.indices.push_back(i);
        pane.tabs = {start, area.top, edge, area.top};
        const auto selected = groupTab(group);
        const int modeWidth = selected < tabs_.size() && tabs_[selected].diff ? (csvDiffTab(group) ? 204 : 136) : (htmlTab(group) || csvTab(group)) ? 160 : 0;
        const bool terminal = selected < tabs_.size() && !tabs_[selected].terminalId.empty();
        const int addWidth = terminal ? std::min(MulDiv(58, dpi_, 96), std::max(0, edge - start)) : 0;
        const int toolsWidth = std::min(MulDiv(modeWidth, dpi_, 96), std::max(0, edge - start - addWidth) / 2);
        // Diff options join the modes on the last row, or are left out where
        // they would leave too little room for a tab.
        std::vector<std::pair<DiffControl, int>> diffControls;
        int diffWidth = diffControlsWidth(group, diffControls);
        if (diffWidth > edge - start - addWidth - toolsWidth - MulDiv(160, dpi_, 96)) { diffWidth = 0; diffControls.clear(); }
        std::vector<TabSize> sizes;
        for (const auto i : pane.indices) {
            const auto& tab = tabs_[i];
            const auto title = titleFor(tab);
            // Reserve both title styles and the modified marker from the start.
            const int titleWidth = std::max(renderer_.textWidth(title), renderer_.textWidth(title, true));
            const auto badge = tabBadge(tab, {});
            const int badgeWidth = badge.right > badge.left ? badge.right - badge.left + MulDiv(6, dpi_, 96) : 0;
            sizes.push_back({titleWidth + badgeWidth + MulDiv(tab.terminalId.empty() ? 52 : 78, dpi_, 96), tab.pinned});
        }
        const auto found = std::find(pane.indices.begin(), pane.indices.end(), selected);
        const auto layout = layoutTabs(sizes, edge - start, edge - start - addWidth - toolsWidth - diffWidth, MulDiv(56, dpi_, 96), maxRows,
            pane.firstRow, revealTab ? static_cast<size_t>(found - pane.indices.begin()) : sizes.size());
        pane.starts = layout.starts; pane.rows = layout.rows; pane.firstRow = layout.firstRow;
        for (size_t j = 0; j < pane.indices.size(); ++j) {
            const auto& tab = layout.tabs[j];
            const int top = area.top + (static_cast<int>(tab.row) - static_cast<int>(pane.firstRow)) * rowHeight;
            tabRects_[pane.indices[j]] = {start + tab.left, top, start + tab.right, top + rowHeight};
        }
        pane.tabs.bottom = std::min(area.bottom, area.top + static_cast<int>(std::max<size_t>(1, pane.rows)) * rowHeight);
        pane.body = {start, pane.tabs.bottom, edge, area.bottom};
        // Controls beside the tabs always share the last visible row (see
        // layoutTabs); a control on another row would rewrap the tabs above.
        const int lastRowTop = area.top + static_cast<int>(std::max<size_t>(1, pane.rows) - 1) * rowHeight;
        if (addWidth) {
            const int dropdown = std::min(MulDiv(24, dpi_, 96), addWidth);
            pane.add = {edge - addWidth, lastRowTop, edge - dropdown, pane.tabs.bottom};
            pane.dropdown = {edge - dropdown, lastRowTop, edge, pane.tabs.bottom};
        }
        if (toolsWidth) pane.tools = {edge - addWidth - toolsWidth, lastRowTop, edge - addWidth, pane.tabs.bottom};
        if (diffWidth) {
            int left = edge - addWidth - toolsWidth - diffWidth;
            pane.diffTools = {left, lastRowTop, left + diffWidth, pane.tabs.bottom};
            for (const auto& control : diffControls) {
                pane.diffControls.push_back({control.first, RECT{left, lastRowTop, left + control.second, pane.tabs.bottom}});
                left += control.second;
            }
        }
        if (pane.overflow()) {
            const int top = pane.tabs.top + static_cast<int>(pane.rows - 1) * rowHeight;
            const LONG right = pane.tabRight(top);
            pane.paging = {std::max<LONG>(start, right - MulDiv(56, dpi_, 96)), top, right, pane.tabs.bottom};
        }
    }
    updateTabs(false);

    struct Placement { HWND window; int x, y, width, height, flags; };
    const int activityButtonLeft = activityLeft + (sidebarOnRight ? 1 : 0);
    std::vector<Placement> panes{
        {explorerButton_, activityButtonLeft, 0, activityWidth_ - 1, activityWidth_, SWP_SHOWWINDOW},
        {searchButton_, activityButtonLeft, static_cast<int>(1 + contextActivities_.size()) * activityWidth_, activityWidth_ - 1, activityWidth_, SWP_SHOWWINDOW},
        {tree_, sidebarLeft, sidebarHeader_, side, std::max(0, content - sidebarHeader_), showExplorer ? SWP_SHOWWINDOW : SWP_HIDEWINDOW},
        {gitTree_, sidebarLeft, gitTop, side, std::max(0, content - gitTop), showGitFiles ? SWP_SHOWWINDOW : SWP_HIDEWINDOW},
        {gitCommit_.window(), sidebarLeft + MulDiv(12, dpi_, 96), sidebarHeader_ + MulDiv(8, dpi_, 96), std::max(0, side - MulDiv(24, dpi_, 96)), MulDiv(62, dpi_, 96), sidebarVisible_ && activeSidebar_ == Sidebar::Git ? SWP_SHOWWINDOW : SWP_HIDEWINDOW},
        {searchPane_.window(), sidebarLeft, sidebarHeader_, side, std::max(0, content - sidebarHeader_), sidebarVisible_ && activeSidebar_ == Sidebar::Search ? SWP_SHOWWINDOW : SWP_HIDEWINDOW},
        {terminal_.container(), 0, 0, 0, 0, SWP_HIDEWINDOW}
    };
    for (size_t i = 0; i < contextActivities_.size(); ++i)
        panes.push_back({contextActivities_[i]->window(), activityButtonLeft, static_cast<int>(1 + i) * activityWidth_, activityWidth_ - 1, activityWidth_, SWP_SHOWWINDOW});
    for (size_t i = 0; i < gitActivities_.size(); ++i)
        panes.push_back({gitActivities_[i]->window(), activityButtonLeft, static_cast<int>(2 + contextActivities_.size() + i) * activityWidth_, activityWidth_ - 1, activityWidth_, SWP_SHOWWINDOW});
    for (int group = 0; group < groupCount(); ++group) {
        const auto& rect = editorGroups_[group].body;
        const auto selected = groupTab(group);
        const bool show = rect.bottom > rect.top && (selected == tabs_.size() || tabs_[selected].terminalId.empty());
        panes.push_back({viewers_[group].window(), rect.left, rect.top, std::max(0L, rect.right - rect.left), std::max(0L, rect.bottom - rect.top), show ? SWP_SHOWWINDOW : SWP_HIDEWINDOW});
    }
    for (size_t i = 0; i < terminal_.dockCount(); ++i) {
        const auto found = std::find_if(tabs_.begin(), tabs_.end(), [&](const Tab& tab) { return tab.terminalId == terminal_.dockConfiguration(i).id; });
        if (found == tabs_.end()) continue;
        const auto& rect = editorGroups_[found->group].body;
        terminal_.dockPlace(i, found->group, found->displayed, found->pinned);
        if (found->displayed && found->group == focusedGroup_) terminal_.dockSelect(i, found->group);
        panes.push_back({terminal_.dockWindow(i), rect.left, rect.top, std::max(0L, rect.right - rect.left), std::max(0L, rect.bottom - rect.top), found->displayed && rect.bottom > rect.top ? SWP_SHOWWINDOW : SWP_HIDEWINDOW});
    }
    // Move every pane before painting. Copying old window pixels during a
    // Direct2D resize can carry the previous splitter into the new layout.
    constexpr UINT flags = SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOREDRAW | SWP_NOCOPYBITS;
    HDWP positions = BeginDeferWindowPos(static_cast<int>(panes.size()));
    for (const auto& pane : panes) {
        if (!positions) break;
        positions = DeferWindowPos(positions, pane.window, nullptr, pane.x, pane.y, pane.width, pane.height, flags | pane.flags);
    }
    if (!positions || !EndDeferWindowPos(positions)) {
        for (const auto& pane : panes)
            SetWindowPos(pane.window, nullptr, pane.x, pane.y, pane.width, pane.height, flags | pane.flags);
    }
    // WM_PAINT can be delayed by a stream of mouse moves. Present the parent
    // and all visible panes now, including the area the old splitters occupied.
    terminal_.acknowledge();
    quickOpen_.layout();
    comparePicker_.layout();
    if (tabDrag_ && tabDrag_->active) updateTabDrag(tabDrag_->point);
    RedrawWindow(window_, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_UPDATENOW);
}
void ProjectRuntime::Impl::paint() {
    Renderer::Paint paint(renderer_, window_); if (!paint) return;
    auto& dc = renderer_;
    RECT r{}; GetClientRect(window_, &r);
    dc.fill(r, border);
    auto scaled = [&](int v) { return MulDiv(v, dpi_, 96); };
    dc.fill(activityRect_, background);
    const int activityBorder = sidebarOnRight ? activityRect_.left : activityRect_.right - 1;
    dc.fill({activityBorder, 0, activityBorder + 1, activityRect_.bottom}, border);
    if (sidebarVisible_) {
        dc.fill(sidebarRect_, panel);
        const int left = sidebarRect_.left + scaled(14), edge = sidebarRect_.right - scaled(12), top = sidebarHeader_;
        const auto collapse = collapseButton();
        dc.label({left, 0, collapse.right ? collapse.left - scaled(6) : edge, top}, activeSidebar_ == Sidebar::Explorer ? L"EXPLORER" : activeSidebar_ == Sidebar::Context ? L"CONTEXT" : activeSidebar_ == Sidebar::Git ? L"SOURCE CONTROL" : L"SEARCH", foreground);
        if (collapse.right) {
            if (collapseHover_) dc.fill(collapse, RGB(255, 255, 255), 0.10f);
            auto icon = collapse; InflateRect(&icon, -scaled(4), -scaled(4));
            dc.icon(Renderer::Icon::CollapseAll, icon, foreground);
        }
        const auto more = moreButton();
        if (more.right) {
            if (moreHover_) dc.fill(more, RGB(255, 255, 255), 0.10f);
            auto icon = more; InflateRect(&icon, -scaled(4), -scaled(4));
            dc.icon(Renderer::Icon::More, icon, foreground);
        }
        dc.fill({sidebarRect_.left, top - 1, sidebarRect_.right, top}, border);
        if (activeSidebar_ == Sidebar::Git) {
            dc.fill({sidebarRect_.left, top + gitHeader_ - 1, sidebarRect_.right, top + gitHeader_}, border);
            if (!changes_.child()) {
                const std::wstring message = root_.empty() ? L"Open a folder to view source control." : !git_ || branchesLoading_ ? L"Loading source control…" : !git_->error.empty() ? L"Git unavailable.\n" + git_->error.substr(0, 2048) + L"\nPress F5 to retry." : git_->repositories.empty() ? L"No Git repositories found in this folder." : !branchError_.empty() ? branchError_ + L"\nPress F5 to retry." : L"No branches or commits yet.";
                dc.label({left, top + gitHeader_ + scaled(16), edge, sidebarRect_.bottom - scaled(12)}, message, muted, DT_LEFT | DT_TOP | DT_WORDBREAK);
            }
        } else if (root_.empty()) {
            dc.label({left, top + scaled(16), edge, sidebarRect_.bottom - scaled(12)}, L"Open a folder with Ctrl+O to browse files.", muted, DT_LEFT | DT_TOP | DT_WORDBREAK);
        } else if (activeSidebar_ == Sidebar::Context && !contextRoot_) {
            const bool project = pathKey(contextOwner()) == pathKey(root_);
            const std::wstring message = contextLoading_ ? L"Loading…" : project ?
                std::wstring(L"No ") + contextFolderName + L" folder in this project.\nCreate one at the project root to show it here." :
                std::wstring(L"No ") + contextFolderName + L" folder in " + repositoryLabel(contextOwner()) + L".";
            dc.label({left, top + scaled(16), edge, sidebarRect_.bottom - scaled(12)}, message, muted, DT_LEFT | DT_TOP | DT_WORDBREAK);
        }
    }
    {
        for (const auto& pane : editorGroups_) dc.fill(pane.tabs, background);
        for (const auto i : visibleTabs_) {
            const auto rect = tabBounds(i);
            const bool active = tabs_[i].displayed;
            dc.fill(rect, active ? panel : background);
            if (active) dc.fill({rect.left, rect.top, rect.right, rect.top + scaled(2)}, accent);
            const auto title = titleFor(tabs_[i]);
            if (!tabs_[i].terminalId.empty()) {
                const auto index = terminalIndex(tabs_[i].terminalId);
                if (index < terminal_.dockCount()) {
                    drawAiStatus(dc, {rect.left, rect.top, rect.left + scaled(26), rect.bottom}, terminal_.dockIndicator(index), dpi_);
                    if (terminal_.dockStatus(index).unread) drawUnreadDot(dc, rect.right - scaled(16), rect.top, dpi_);
                }
            }
            const auto badge = tabBadge(tabs_[i], rect);
            if (badge.right > badge.left) {
                dc.fillRounded(badge, accent, (badge.bottom - badge.top) / 2.0f);
                dc.label(badge, std::to_wstring(tabChanges(tabs_[i])), background, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            }
            dc.label({rect.left + scaled(tabs_[i].terminalId.empty() ? 12 : 32), rect.top, badge.right > badge.left ? badge.left - scaled(6) : rect.right - scaled(40), rect.bottom}, title, active ? foreground : muted,
                DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS, tabs_[i].preview);
            // Draw unsaved state outside the ellipsized filename, before the
            // close/pin control. This also applies to editable diff tabs.
            if (tabs_[i].buffer && tabs_[i].buffer->dirty())
                dc.label({rect.right - scaled(40), rect.top, rect.right - scaled(28), rect.bottom}, L"*", active ? foreground : muted,
                    DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            if (tabs_[i].pinned) {
                const float x = static_cast<float>(rect.right - scaled(16)), y = static_cast<float>((rect.top + rect.bottom) / 2);
                const float unit = static_cast<float>(dpi_) / 96.0f;
                const auto pinLine = [&](int x1, int y1, int x2, int y2) {
                    dc.line(x + x1 * unit, y + y1 * unit, x + x2 * unit, y + y2 * unit, accent, unit);
                };
                pinLine(-4, -7, 4, -7); pinLine(-3, -7, -3, -2); pinLine(3, -7, 3, -2);
                pinLine(-3, -2, -6, 2); pinLine(3, -2, 6, 2); pinLine(-6, 2, 6, 2); pinLine(0, 2, 0, 8);
            } else dc.label({rect.right - scaled(28), rect.top, rect.right - scaled(4), rect.bottom}, L"×", muted, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            dc.fill({rect.right - 1, rect.top, rect.right, rect.bottom}, border);
        }
        for (int group = 0; group < groupCount(); ++group) {
            const auto& pane = editorGroups_[group];
            dc.label(pane.add, L"+", foreground, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            dc.label(pane.dropdown, L"⌄", muted, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            const bool html = htmlTab(group);
            const bool csv = csvTab(group);
            // A one-sided diff is shown Inline whichever layout was chosen.
            const int selectedMode = html ? viewers_[group].htmlPreview() : csv ? viewers_[group].csvTable() :
                viewers_[group].csvDiffTable() ? 2 : viewers_[group].diffInline() || viewers_[group].diffForcedInline();
            const bool table = viewers_[group].csvDiffTable();
            const auto shown = groupTab(group);
            const bool fullFile = diffOptions_.full(shown < tabs_.size() && tabs_[shown].allChanges);
            for (const auto& [control, rect] : pane.diffControls) {
                const bool enabled = !table && (control != DiffControl::Context || !fullFile);
                const auto color = enabled ? foreground : muted;
                const int middle = (rect.top + rect.bottom) / 2;
                if (control == DiffControl::OneFile || control == DiffControl::FullFile) {
                    const bool checked = control == DiffControl::OneFile ? diffOptions_.oneFile : fullFile;
                    const RECT box{rect.left + scaled(8), middle - scaled(7), rect.left + scaled(22), middle + scaled(7)};
                    dc.fillRounded(box, checked && enabled ? accent : muted, static_cast<float>(scaled(3)));
                    if (!checked) { auto inner = box; InflateRect(&inner, -1, -1); dc.fillRounded(inner, background, static_cast<float>(scaled(3) - 1)); }
                    else {
                        const float unit = static_cast<float>(dpi_) / 96.0f, x = static_cast<float>(box.left), y = static_cast<float>(box.top);
                        dc.line(x + 3 * unit, y + 7 * unit, x + 6 * unit, y + 10 * unit, background, 1.8f * unit);
                        dc.line(x + 6 * unit, y + 10 * unit, x + 11 * unit, y + 4 * unit, background, 1.8f * unit);
                    }
                    dc.label({box.right + scaled(6), rect.top, rect.right, rect.bottom}, control == DiffControl::OneFile ? L"1ファイルずつ表示" : L"Show full file",
                        color, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
                } else if (control == DiffControl::PreviousFile || control == DiffControl::NextFile) {
                    const bool next = control == DiffControl::NextFile;
                    const size_t files = viewers_[group].diffFileCount(), index = viewers_[group].diffFileIndex();
                    const bool available = enabled && (next ? index + 1 < files : index > 0);
                    dc.label(rect, next ? L"›" : L"‹", available ? foreground : muted, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                } else if (control == DiffControl::FileNumber) {
                    const size_t files = viewers_[group].diffFileCount();
                    dc.label(rect, files ? std::to_wstring(viewers_[group].diffFileIndex() + 1) + L" / " + std::to_wstring(files) : std::wstring(L"– / –"),
                        color, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                } else {
                    RECT button{rect.left + scaled(4), middle - scaled(12), rect.right - scaled(4), middle + scaled(12)};
                    dc.fillRounded(button, border, static_cast<float>(scaled(4)));
                    if (control == DiffControl::Context)
                        dc.label(button, diffOptions_.moreContext ? L"Less Context" : L"More Context", color, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                    else {
                        dc.label({button.left + scaled(8), button.top, button.right - scaled(20), button.bottom}, diffSideLabel(diffOptions_.side), color, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
                        dc.label({button.right - scaled(20), button.top, button.right - scaled(4), button.bottom}, L"⌄", color, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                    }
                }
            }
            for (int mode = 0; mode < editorModeCount(group); ++mode) {
                const auto button = editorModeButton(group, mode);
                dc.fill(button, mode == selectedMode ? rgb(50, 70, 94) : background);
                dc.label(button, html || csv ? (mode ? (csv ? L"Table" : L"Preview") : L"Source") : (mode == 2 ? L"Table" : mode ? L"Inline" : L"Split"), mode == selectedMode ? foreground : muted,
                    DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            }
            if (pane.overflow()) {
                dc.label(pane.pageButton(false), L"‹", pane.firstRow ? foreground : muted, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                dc.label(pane.pageButton(true), L"›", pane.firstRow + pane.rows < pane.starts.size() ? foreground : muted, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            }
            for (size_t row = 1; row <= pane.rows; ++row) { const int bottom = pane.tabs.top + static_cast<int>(row) * scaled(34); dc.fill({pane.tabs.left, bottom - 1, pane.tabs.right, bottom}, border); }
        }
    }
}
void ProjectRuntime::Impl::selectSidebar(Sidebar sidebar, bool toggle, const std::optional<std::wstring>& seed) {
    sidebarVisible_ = !toggle || !sidebarVisible_ || activeSidebar_ != sidebar;
    activeSidebar_ = sidebar; layout();
    selectActivities(); searchPane_.active(sidebarVisible_ && sidebar == Sidebar::Search && active_);
    if (owner_ && owner_->changed) owner_->changed();
    if (!sidebarVisible_) { SetFocus(selectedWindow()); return; }
    if (sidebar == Sidebar::Search) { searchPane_.focus(seed); return; }
    if (sidebar == Sidebar::Git) refreshGit();
    // layout() already started loading the way to .context.
    if (sidebar == Sidebar::Context) InvalidateRect(window_, &sidebarRect_, FALSE);
    if (explorerSidebar()) explorer_.showSelection();
    const HWND button = sidebar == Sidebar::Context ? contextButton() : explorerButton_;
    SetFocus(explorerSidebar() ? (IsWindowVisible(tree_) ? tree_ : button) : (IsWindowVisible(gitTree_) ? gitTree_ : gitButton()));
}
RECT ProjectRuntime::Impl::collapseButton() const {
    if (!sidebarVisible_ || activeSidebar_ == Sidebar::Search) return {};
    const int size = MulDiv(26, dpi_, 96), right = sidebarRect_.right - MulDiv(10, dpi_, 96) - (activeSidebar_ == Sidebar::Git ? size : 0);
    const int top = (sidebarHeader_ - size) / 2;
    return {right - size, top, right, top + size};
}
// SOURCE CONTROL places its view menu to the right of Collapse All.
RECT ProjectRuntime::Impl::moreButton() const {
    if (!sidebarVisible_ || activeSidebar_ != Sidebar::Git) return {};
    const int size = MulDiv(26, dpi_, 96), right = sidebarRect_.right - MulDiv(10, dpi_, 96);
    const int top = (sidebarHeader_ - size) / 2;
    return {right - size, top, right, top + size};
}
void ProjectRuntime::Impl::moreMenu() {
    const auto button = moreButton(); if (!button.right) return;
    HMENU menu = CreatePopupMenu(); if (!menu) return;
    // Offer only the layout that is not currently shown.
    AppendMenuW(menu, MF_STRING, gitTreeView_ ? gitViewListCommand : gitViewTreeCommand, gitTreeView_ ? L"View as List" : L"View as Tree");
    POINT screen{button.left, button.bottom}; ClientToScreen(window_, &screen);
    const UINT command = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_LEFTALIGN | TPM_TOPALIGN, screen.x, screen.y, 0, window_, nullptr);
    DestroyMenu(menu);
    if (command == gitViewTreeCommand || command == gitViewListCommand) setGitView(command == gitViewTreeCommand);
}
void ProjectRuntime::Impl::collapseSidebar() {
    if (!sidebarVisible_ || activeSidebar_ == Sidebar::Search) return;
    if (activeSidebar_ == Sidebar::Context) {
        const auto folder = node(contextRoot_); if (!folder) return;
        pendingExplorerFile_.clear(); pendingTreeSelection_.clear(); pendingTreeSelections_.clear();
        // Collapse only .context's subtree; the rest of Explorer keeps its state.
        forgetExpanded(folder->path);
        for (const auto& pair : nodes_) if (const auto n = node(pair.second); n && folder->path.contains(n->path)) n->expandRequested = false;
        explorer_.collapseAll();
        if (IsWindowVisible(tree_)) SetFocus(tree_);
    } else if (activeSidebar_ == Sidebar::Explorer) {
        pendingExplorerFile_.clear(); pendingTreeSelection_.clear(); pendingTreeSelections_.clear();
        expandedPaths_.clear();
        // Pending directory completions must not reopen the tree after this action.
        for (const auto& pair : nodes_) if (const auto n = node(pair.second)) n->expandRequested = false;
        explorer_.collapseAll(); restoredScroll_ = true;
        if (IsWindowVisible(tree_)) SetFocus(tree_);
    } else {
        collapsingSidebar_ = true;
        changes_.collapseAll();
        collapsingSidebar_ = false;
        pendingGitSelection_.clear(); restoreGitTop_ = restoreGitLeft_ = 0;
        refreshAllChanges();
        if (IsWindowVisible(gitTree_)) SetFocus(gitTree_);
    }
    if (owner_ && owner_->changed) owner_->changed();
}
void ProjectRuntime::Impl::setGitView(bool tree) {
    if (gitTreeView_ == tree) return;
    gitTreeView_ = tree;
    const int top = changes_.top(), left = changes_.left();
    {
        Tree::Batch batch(changes_);
        std::vector<TreeItem> commits, pending;
        for (auto item = changes_.child(); item; item = changes_.next(item)) pending.push_back(item);
        while (!pending.empty()) {
            const auto item = pending.back(); pending.pop_back(); const auto n = historyNode(item);
            if (n->kind == HistoryKind::Commit || n->kind == HistoryKind::Compare) { if (n->loaded) commits.push_back(item); }
            else if (n->kind == HistoryKind::Branch || n->kind == HistoryKind::Repository)
                for (auto child = changes_.child(item); child; child = changes_.next(child)) pending.push_back(child);
        }
        for (const auto item : commits) updateCommitFiles(item);
        updateGitFiles();
    }
    changes_.restoreScroll(top, left);
    saveTab();
    for (int group = 0; group < groupCount(); ++group) {
        const auto index = groupTab(group);
        if (index < tabs_.size() && tabs_[index].diff && tabs_[index].allChanges) loadTab(true, group);
    }
    if (IsWindowVisible(gitTree_)) SetFocus(gitTree_);
}
std::wstring ProjectRuntime::Impl::repositoryLabel(const ResourceId& root) const {
    if (root_.contains(root) && pathKey(root_) != pathKey(root)) return root.lexically_relative(root_).generic_wstring();
    return root.filename().empty() ? root.native() : root.filename().native();
}
SourceNode* ProjectRuntime::Impl::sourceNode(TreeItem item) const {
    const auto n = historyNode(item); return n && n->kind == HistoryKind::Source ? &n->source : nullptr;
}
std::wstring ProjectRuntime::Impl::gitVisibilityPrefix(const ResourceId& root, GitDiffKind kind, const std::string& revision) const {
    if (kind == GitDiffKind::Compare) return L"compare:" + pathKey(root) + L"\n" + wide(revision) + L"\n";
    if (kind == GitDiffKind::Commit) return L"commit:" + pathKey(root) + L"\n" + wide(revision) + L"\n";
    return (git_ && git_->repositories.size() > 1 ? L"repository:" + pathKey(root) + L"\n" : std::wstring{}) +
        (kind == GitDiffKind::Staged ? L"staged:" : L"changes:");
}
std::wstring ProjectRuntime::Impl::gitVisibilityPath(TreeItem item) const {
    if (const auto source = sourceNode(item)) return source->directory || source->group ? std::wstring{} : source->path;
    const auto n = historyNode(item);
    return n && n->kind == HistoryKind::File ? gitVisibilityPrefix(n->root, n->diffKind, n->revision) + n->path.lexically_relative(n->root).generic_wstring() : std::wstring{};
}
const GitResult* ProjectRuntime::Impl::selectedRepository() const {
    if (!git_ || git_->repositories.empty()) return nullptr;
    for (const auto& repo : git_->repositories) if (pathKey(repo->root) == pathKey(gitRepository_)) return repo.get();
    return git_->repositories.front().get();
}
const ResourceId& ProjectRuntime::Impl::contextOwner() const {
    for (const auto& owner : contextOwners_) if (pathKey(owner) == pathKey(contextOwner_)) return owner;
    return root_;
}
TreeItem ProjectRuntime::Impl::findContextFolder(TreeItem* pending) const {
    if (pending) *pending = 0;
    if (!rootItem_ || root_.empty()) return 0;
    const auto target = contextFolder();
    const auto folder = [&](TreeItem item) {
        const auto n = node(item);
        return explorer_.item(item) && n && n->directory && !n->unsupported && pathKey(n->path) == pathKey(target);
    };
    if (folder(contextRoot_)) return contextRoot_;
    // Walk only the target's ancestors; retained children stay usable while a refresh reloads them.
    for (auto item = rootItem_; const auto n = node(item);) {
        if (folder(item)) return item;
        if (!n->directory || n->reparse || n->unsupported || !n->path.contains(target)) return 0;
        auto child = explorer_.child(item);
        for (; child; child = explorer_.next(child)) if (const auto value = node(child); value && !value->unsupported && value->path.contains(target)) break;
        if (!child) {
            if (!n->loaded && pending) *pending = item;
            return 0;
        }
        item = child;
    }
    return 0;
}
bool ProjectRuntime::Impl::inContextFolder(TreeItem item) const {
    if (!contextRoot_) return false;
    for (; item; item = explorer_.item(item) ? explorer_.item(item)->parent : 0) if (item == contextRoot_) return true;
    return false;
}
bool ProjectRuntime::Impl::syncContextTree() {
    const bool context = activeSidebar_ == Sidebar::Context, shown = !contextTree_ || contextRoot_;
    const auto key = context ? pathKey(contextFolder()) : std::wstring{};
    TreeItem pending = 0;
    const auto folder = findContextFolder(&pending);
    contextLoading_ = context && pending;
    if (context) {
        // Reload the path to .context after a refresh, without expanding it in Explorer.
        for (TreeItem item = folder; item && item != rootItem_;) {
            const auto value = explorer_.item(item); if (!value) break;
            item = value->parent;
            if (const auto n = node(item); n && !n->loaded && !n->loading && !n->loadFailed) requestDirectory(item, item == rootItem_);
        }
        if (pending) if (const auto n = node(pending); n && !n->loading && !n->loadFailed) requestDirectory(pending, pending == rootItem_);
    }
    const bool switched = context != contextTree_ || key != contextKey_, moved = folder != contextRoot_;
    if (switched) (contextTree_ ? contextViews_[contextKey_] : explorerView_) = {explorer_.top(), explorer_.left(), explorer_.selection()};
    contextTree_ = context; contextKey_ = key; contextRoot_ = folder;
    if (switched || moved) {
        // Without .context the tree is hidden, so its root does not matter.
        explorer_.setRoot(context ? folder : 0);
        if (context && folder) if (const auto value = explorer_.item(folder); value && value->expandable && !value->expanded) explorer_.expand(folder, true);
        if (switched) {
            const auto saved = context ? contextViews_.find(key) : contextViews_.end();
            const auto view = !context ? explorerView_ : saved != contextViews_.end() ? saved->second : TreeView{};
            if (explorer_.item(view.selection) && (!context || inContextFolder(view.selection))) explorer_.select(view.selection, false);
            explorer_.restoreScroll(view.top, view.left);
        }
    }
    return shown != (!context || folder);
}
HWND ProjectRuntime::Impl::contextButton() const {
    for (size_t i = 0; i < contextActivities_.size() && i < contextOwners_.size(); ++i)
        if (pathKey(contextOwners_[i]) == pathKey(contextOwner())) return contextActivities_[i]->window();
    return contextActivities_.front()->window();
}
void ProjectRuntime::Impl::syncContextActivities() {
    std::vector<ResourceId> owners{root_};
    if (git_) for (const auto& repo : git_->repositories)
        if (repo->context && pathKey(repo->root) != pathKey(root_)) owners.push_back(repo->root);
    const bool resized = contextActivities_.size() != owners.size();
    while (contextActivities_.size() > owners.size()) {
        const auto button = contextActivities_.back()->window();
        TOOLINFOW tip{}; tip.cbSize = sizeof(tip); tip.hwnd = window_; tip.uId = reinterpret_cast<UINT_PTR>(button);
        SendMessageW(tooltips_, TTM_DELTOOLW, 0, reinterpret_cast<LPARAM>(&tip));
        if (GetFocus() == button) SetFocus(contextActivities_.front()->window());
        DestroyWindow(button); contextActivities_.pop_back();
    }
    while (contextActivities_.size() < owners.size()) {
        const auto index = contextActivities_.size();
        auto button = std::make_unique<ActivityButton>();
        button->create(window_, instance_, L"Context", contextCommand, Renderer::Icon::Context);
        button->setDpi(dpi_);
        button->clicked = [this, index] { selectContext(index); };
        const auto window = button->window();
        // The palette must clip every pane beneath it.
        SetWindowLongPtrW(window, GWL_STYLE, GetWindowLongPtrW(window, GWL_STYLE) | WS_CLIPSIBLINGS);
        TOOLINFOW tip{}; tip.cbSize = sizeof(tip); tip.uFlags = TTF_IDISHWND | TTF_SUBCLASS; tip.hwnd = window_; tip.uId = reinterpret_cast<UINT_PTR>(window);
        tip.lpszText = const_cast<wchar_t*>(L"Context (.context)");
        SendMessageW(tooltips_, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&tip));
        contextActivities_.push_back(std::move(button));
    }
    contextOwners_ = std::move(owners);
    const bool multiple = contextOwners_.size() > 1;
    for (size_t i = 0; i < contextActivities_.size(); ++i) {
        const auto& owner = contextOwners_[i];
        auto title = !multiple ? std::wstring(L"Context") :
            L"Context: " + (i == 0 ? (root_.filename().empty() ? root_.native() : root_.filename().native()) : repositoryLabel(owner));
        auto& button = *contextActivities_[i];
        button.setTitle(title);
        title += std::wstring(L" (") + contextFolderName + L")";
        TOOLINFOW tip{}; tip.cbSize = sizeof(tip); tip.hwnd = window_; tip.uId = reinterpret_cast<UINT_PTR>(button.window()); tip.lpszText = title.data();
        SendMessageW(tooltips_, TTM_UPDATETIPTEXTW, 0, reinterpret_cast<LPARAM>(&tip));
    }
    selectActivities();
    // A removed button's .context falls back to the project root's.
    if (resized) layout(false);
    else if (activeSidebar_ == Sidebar::Context && syncContextTree()) layout(false);
    if (activeSidebar_ == Sidebar::Context) InvalidateRect(window_, &sidebarRect_, FALSE);
}
void ProjectRuntime::Impl::selectContext(size_t index) {
    if (index >= contextOwners_.size()) return;
    if (pathKey(contextOwners_[index]) == pathKey(contextOwner())) { selectSidebar(Sidebar::Context, true); return; }
    contextOwner_ = contextOwners_[index];
    selectSidebar(Sidebar::Context);
}
HWND ProjectRuntime::Impl::gitButton() const {
    const auto repo = selectedRepository();
    if (repo && gitActivities_.size() == git_->repositories.size())
        for (size_t i = 0; i < gitActivities_.size(); ++i) if (git_->repositories[i].get() == repo) return gitActivities_[i]->window();
    return gitActivities_.front()->window();
}
void ProjectRuntime::Impl::selectActivities() {
    const auto repo = selectedRepository();
    const bool git = sidebarVisible_ && activeSidebar_ == Sidebar::Git;
    explorerActivity_.select(sidebarVisible_ && activeSidebar_ == Sidebar::Explorer);
    const bool context = sidebarVisible_ && activeSidebar_ == Sidebar::Context;
    for (size_t i = 0; i < contextActivities_.size(); ++i)
        contextActivities_[i]->select(context && i < contextOwners_.size() && pathKey(contextOwners_[i]) == pathKey(contextOwner()));
    searchActivity_.select(sidebarVisible_ && activeSidebar_ == Sidebar::Search);
    for (size_t i = 0; i < gitActivities_.size(); ++i)
        gitActivities_[i]->select(git && (gitActivities_.size() == 1 || (git_ && i < git_->repositories.size() && git_->repositories[i].get() == repo)));
}
void ProjectRuntime::Impl::resizeGitActivities(size_t count) {
    while (gitActivities_.size() > count) {
        const auto button = gitActivities_.back()->window();
        TOOLINFOW tip{}; tip.cbSize = sizeof(tip); tip.hwnd = window_; tip.uId = reinterpret_cast<UINT_PTR>(button);
        SendMessageW(tooltips_, TTM_DELTOOLW, 0, reinterpret_cast<LPARAM>(&tip));
        if (GetFocus() == button) SetFocus(gitActivities_.front()->window());
        DestroyWindow(button); gitActivities_.pop_back();
    }
    while (gitActivities_.size() < count) {
        const auto index = gitActivities_.size();
        auto button = std::make_unique<ActivityButton>();
        button->create(window_, instance_, L"Source Control", gitCommand, Renderer::Icon::SourceControl);
        button->setDpi(dpi_);
        button->clicked = [this, index] { selectGitRepository(index); };
        const auto window = button->window();
        // The palette must clip every pane beneath it.
        SetWindowLongPtrW(window, GWL_STYLE, GetWindowLongPtrW(window, GWL_STYLE) | WS_CLIPSIBLINGS);
        TOOLINFOW tip{}; tip.cbSize = sizeof(tip); tip.uFlags = TTF_IDISHWND | TTF_SUBCLASS; tip.hwnd = window_; tip.uId = reinterpret_cast<UINT_PTR>(window);
        tip.lpszText = const_cast<wchar_t*>(L"Source Control (Ctrl+Shift+G)");
        SendMessageW(tooltips_, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&tip));
        gitActivities_.push_back(std::move(button));
    }
}
void ProjectRuntime::Impl::syncGitActivities() {
    const bool multiple = git_ && git_->repositories.size() > 1;
    const size_t count = multiple ? git_->repositories.size() : 1;
    const bool resized = gitActivities_.size() != count;
    resizeGitActivities(count);
    for (size_t i = 0; i < count; ++i) {
        const auto repo = multiple ? git_->repositories[i].get() : nullptr;
        auto title = repo ? L"Source Control: " + repositoryLabel(repo->root) : std::wstring(L"Source Control");
        auto& button = *gitActivities_[i];
        button.setTitle(title);
        title += L" (Ctrl+Shift+G)";
        TOOLINFOW tip{}; tip.cbSize = sizeof(tip); tip.hwnd = window_; tip.uId = reinterpret_cast<UINT_PTR>(button.window()); tip.lpszText = title.data();
        SendMessageW(tooltips_, TTM_UPDATETIPTEXTW, 0, reinterpret_cast<LPARAM>(&tip));
        button.setBadgeCount(repo ? repo->changed + repo->untracked : git_ ? git_->changed + git_->untracked : 0);
    }
    selectActivities();
    if (resized) layout(false);
}
void ProjectRuntime::Impl::updateCommitRepositories() {
    std::vector<GitCommitPane::Repository> repositories;
    if (const auto repo = selectedRepository(); repo && repo->error.empty()) repositories.push_back({repo->root, repositoryLabel(repo->root)});
    gitCommit_.repositories(std::move(repositories));
}
void ProjectRuntime::Impl::selectGitRepository(size_t index) {
    const auto current = selectedRepository();
    const auto target = git_ && git_->repositories.size() > 1 && index < git_->repositories.size() ? git_->repositories[index].get() : current;
    if (target == current) { selectSidebar(Sidebar::Git, true); return; }
    // Never mix repositories: drop the previous repository's rows before loading.
    gitRepository_ = target->root;
    changes_.clear(); branchesLoaded_ = false; branchError_.clear(); ++branchRequest_; branchesLoading_ = true;
    pendingGitSelection_.clear(); restoreGitTop_ = restoreGitLeft_ = 0;
    updateCommitRepositories();
    updateGitFiles();
    statusDirty_ = true;
    selectSidebar(Sidebar::Git);
}
void ProjectRuntime::Impl::refreshAllChanges() {
    if (collapsingSidebar_) return;
    saveTab();
    for (int group = 0; group < groupCount(); ++group) {
        const auto index = groupTab(group);
        if (index < tabs_.size() && tabs_[index].diff && tabs_[index].allChanges) loadTab(true, group);
    }
    InvalidateRect(gitTree_, nullptr, FALSE);
}
void ProjectRuntime::Impl::clearHistoryChildren(TreeItem item) {
    // Working changes belong to the branch, independently of history loading.
    for (auto child = changes_.child(item); child;) {
        const auto next = changes_.next(child);
        if (!sourceNode(child)) changes_.erase(child);
        child = next;
    }
}
void ProjectRuntime::Impl::sortHistory(TreeItem item) {
    changes_.sort(item, [](uintptr_t a, uintptr_t b) {
        const auto rank = [](const HistoryNode* node) { return node->kind == HistoryKind::Source ? (node->source.staged ? 0 : 1) : 2; };
        return rank(reinterpret_cast<HistoryNode*>(a)) < rank(reinterpret_cast<HistoryNode*>(b));
    });
}
void ProjectRuntime::Impl::updateGitFiles() {
    const size_t gitChanges = git_ ? git_->changed + git_->untracked : 0;
    syncGitActivities();
    syncContextActivities();
    if (gitChanges_ != gitChanges) { gitChanges_ = gitChanges; if (owner_ && owner_->changed) owner_->changed(); }
    std::wstring selected = wide(pendingGitSelection_);
    const int oldTop = changes_.top(), oldLeft = changes_.left();
    if (const auto source = sourceNode(changes_.selection())) selected = source->path;
    updatingGitFiles_ = true;
    {
        Tree::Batch batch(changes_);
        std::vector<TreeItem> branches, pending;
        for (auto item = changes_.child(); item; item = changes_.next(item)) pending.push_back(item);
        while (!pending.empty()) {
            const auto item = pending.back(); pending.pop_back(); const auto n = historyNode(item);
            if (n->kind == HistoryKind::Branch) branches.push_back(item);
            else if (n->kind == HistoryKind::Repository)
                for (auto child = changes_.child(item); child; child = changes_.next(child)) pending.push_back(child);
        }
        for (const auto branch : branches) for (auto child = changes_.child(branch); child;) {
            const auto next = changes_.next(child);
            if (sourceNode(child)) changes_.erase(child);
            child = next;
        }
        TreeItem selection = changes_.selection();
        if (git_) for (const auto branch : branches) {
            const auto history = historyNode(branch); if (!history->current) continue;
            const auto found = std::find_if(git_->repositories.begin(), git_->repositories.end(), [&](const auto& repo) { return pathKey(repo->root) == pathKey(history->root); });
            if (found == git_->repositories.end() || !(*found)->error.empty()) continue;
            const auto repository = static_cast<size_t>(found - git_->repositories.begin()); const auto& repo = **found;
            const bool multiple = git_->repositories.size() > 1;
            const auto repoKey = multiple ? L"repository:" + pathKey(repo.root) + L"\n" : std::wstring{};
            const auto insertSource = [&](TreeItem parent, std::wstring text, SourceNode source, bool expandable, COLORREF color = foreground) {
                HistoryNode node{HistoryKind::Source, {}, {}, {}}; node.source = std::move(source);
                return insertHistory(parent, std::move(text), std::move(node), expandable, color);
            };
            for (const bool staged : {true, false}) {
                const std::wstring prefix = repoKey + (staged ? L"staged:" : L"changes:");
                std::vector<std::wstring> paths; std::vector<size_t> entries;
                for (size_t i = 0; i < repo.entries.size(); ++i) {
                    const auto& entry = repo.entries[i];
                    if (staged ? !entry.staged : !entry.changed) continue;
                    paths.push_back(entry.path.lexically_relative(repo.root).generic_wstring()); entries.push_back(i);
                }
                const auto group = insertSource(branch, (staged ? L"Staged Changes" : L"Changes") + (L" (" + std::to_wstring(entries.size()) + L")"),
                    {prefix, noGitChange, true, staged, true, repository}, true);
                const auto nodes = buildGitChanges(paths, gitTreeView_);
                std::vector<TreeItem> items; items.reserve(nodes.size());
                for (const auto& node : nodes) {
                    const auto parent = node.parent == noGitChange ? group : items[node.parent];
                    const auto offset = node.parent == noGitChange ? 0 : nodes[node.parent].path.size() + 1;
                    const auto entryIndex = node.directory() ? noGitChange : entries[node.entry];
                    const auto state = node.directory() ? wchar_t{} : staged ? static_cast<wchar_t>(repo.entries[entryIndex].index) : repo.entries[entryIndex].state;
                    const auto item = insertSource(parent, node.path.substr(offset), {prefix + node.path, entryIndex, node.directory(), staged, false, repository},
                        node.directory(), node.directory() ? foreground : stateColor(state));
                    items.push_back(item);
                    if (node.directory()) changes_.expand(item, !collapsedGitPaths_.count(prefix + node.path));
                    if (prefix + node.path == selected || (!multiple && !staged && node.path == selected)) selection = item;
                }
                changes_.expand(group, !collapsedGitPaths_.count(prefix));
                if (selected == prefix) selection = group;
            }
            sortHistory(branch);
        }
        for (auto item = selection; item;) {
            const auto node = changes_.item(item); item = node ? node->parent : 0;
            if (const auto parent = changes_.item(item); parent && !parent->expanded) selection = item;
        }
        changes_.select(selection, false);
    }
    updatingGitFiles_ = false;
    if (git_ && branchesLoaded_) { changes_.restoreScroll(restoreGitTop_ ? restoreGitTop_ : oldTop, restoreGitLeft_ ? restoreGitLeft_ : oldLeft); restoreGitTop_ = restoreGitLeft_ = 0; pendingGitSelection_.clear(); }
    layout(false);
}
void ProjectRuntime::Impl::openGitFile(TreeItem item, bool diff) {
    if (updatingGitFiles_ || !git_) return;
    const auto source = sourceNode(item);
    if (!source) return;
    const auto& node = *source;
    const auto& repo = *git_->repositories[node.repository];
    if (node.group || node.directory || node.entry >= repo.entries.size()) return;
    const auto entry = repo.entries[node.entry];
    if (!diff) {
        openWorkingFile(entry.path);
        return;
    }
    if (entry.state == L'?') { openFile(entry.path); return; }
    openGitDiff(entry.path, node.staged ? GitDiffKind::Staged : GitDiffKind::Changes, {}, false, repo.root);
}
void ProjectRuntime::Impl::openWorkingFile(const ResourceId& path) {
    openFile(path);
    // A normal file tab may already have been switched to diff with F6.
    if (activeTab_ < tabs_.size() && tabs_[activeTab_].diff) {
        saveTab(); tabs_[activeTab_].diff = false; layout(); loadTab();
    }
    SetFocus(selectedWindow());
}
void ProjectRuntime::Impl::stageGitChanges(TreeItem item, bool all) {
    if (updatingGitFiles_ || gitStagePending_ || gitDiscardPending_ || gitStashPending_ || gitCommitPending_ || renamePending_ || !git_ || git_->repositories.empty()) return;
    if (root_.wsl() && (!connected_ || provider_->state() != ConnectionState::Ready)) { status(L"Reconnect WSL before staging changes."); return; }
    const auto source = sourceNode(item);
    if (!source) return;
    const auto& node = *source;
    if (node.repository >= git_->repositories.size()) return;
    const auto& repo = *git_->repositories[node.repository];
    if (!repo.error.empty()) return;
    if (all) { if (!node.group || !changes_.child(item)) return; }
    else if (node.directory || node.entry >= repo.entries.size()) return;
    const bool stage = !node.staged;
    std::vector<std::string> arguments;
    std::wstring name;
    if (all) { arguments = stage ? gitStageAllArguments() : gitUnstageAllArguments(); name = L"all changes in " + repositoryLabel(repo.root); }
    else {
        const auto& entry = repo.entries[node.entry];
        arguments = gitStageArguments({entry.path.lexically_relative(repo.root).generic_u8string(), entry.previousPath, entry.index, entry.worktree}, stage);
        name = entry.path.filename().native();
    }
    const auto args = gitArguments(arguments);
    const auto root = repo.root; const auto provider = provider_; const auto generation = generation_;
    gitStagePending_ = true;
    status((stage ? L"Staging " : L"Unstaging ") + name + L"…");
    gitWorker_->submit(L"git-stage", [this, args, root, provider, generation, name, stage] {
        const auto result = provider->git(args, root, gitWorker_->cancellation());
        gitWorker_->complete([this, generation, name, stage, code = result.code, error = result.error] {
            gitStagePending_ = false;
            if (generation != generation_) return;
            if (code) { refreshGit(); status((stage ? L"Stage failed: " : L"Unstage failed: ") + error); return; }
            refresh(false);
            status((stage ? L"Staged " : L"Unstaged ") + name);
        });
    });
}
void ProjectRuntime::Impl::discardGitChanges(TreeItem item, bool all) {
    if (updatingGitFiles_ || gitStagePending_ || gitDiscardPending_ || gitStashPending_ || gitCommitPending_ || renamePending_ || pastePending_ || createPending_ || !git_) return;
    if (root_.wsl() && (!connected_ || provider_->state() != ConnectionState::Ready)) { status(L"Reconnect WSL before discarding changes."); return; }
    const auto source = sourceNode(item);
    if (!source) return;
    const auto& node = *source;
    if (node.staged || node.repository >= git_->repositories.size()) return;
    const auto& repo = *git_->repositories[node.repository];
    if (all) { if (!node.group || !changes_.child(item)) return; }
    else if (node.group || node.directory || node.entry >= repo.entries.size()) return;
    if (!repo.error.empty()) return;
    if (std::any_of(tabs_.begin(), tabs_.end(), [](const Tab& tab) { return tab.buffer && tab.buffer->saving; })) {
        status(L"Wait for file saves to finish before discarding changes."); return;
    }
    // MessageBox dispatches UI completions. Copy the target before entering it.
    const auto root = repo.root;
    const auto path = all ? std::string{} : repo.entries[node.entry].path.lexically_relative(root).generic_u8string();
    const auto name = all ? repositoryLabel(root) : wide(path);
    const auto provider = provider_; const auto generation = generation_;
    gitDiscardPending_ = true;
    const auto message = all ? L"Discard all unstaged changes in " + root.native() +
        L"?\n\nWorking files will be restored from the index. Untracked files and folders will be permanently deleted. This cannot be undone.\n\n"
        L"Staged changes, ignored files, untracked nested repositories, submodules and unsaved editor text will be kept." :
        L"Discard unstaged changes to " + name + L" in " + root.native() +
        L"?\n\nThis file will be restored from the index, or permanently deleted if it is untracked. This cannot be undone.\n\n"
        L"Staged changes, other files and unsaved editor text will be kept.";
    const auto answer = MessageBoxW(window_, message.c_str(),
        all ? L"Poppy — Discard All Changes" : L"Poppy — Discard Changes", MB_OKCANCEL | MB_ICONWARNING | MB_DEFBUTTON2);
    if (answer != IDOK || generation != generation_) { gitDiscardPending_ = false; return; }
    status(L"Discarding changes in " + name + L"…");
    gitWorker_->submit(L"git-discard", [this, root, provider, generation, name, all, path] {
        // A removed .git must not redirect this destructive operation to a parent.
        auto result = provider->git({L"git.exe", L"--no-optional-locks", L"rev-parse", L"--show-toplevel"}, root, gitWorker_->cancellation());
        if (!result.code && (pathKey(root.at(utf8(trimmed(result.output)))) != pathKey(root))) {
            result.code = 1; result.error = L"The Git repository changed. Refresh before discarding changes.";
        }
        // Read complete status here, rather than using the bounded UI snapshot.
        if (!result.code) result = provider->git(gitArguments(gitStatusArguments()), root, gitWorker_->cancellation());
        if (!result.code) try {
            const auto entries = parseGitStatus(result.output);
            const auto commands = all ? gitDiscardAllArguments(entries) : gitDiscardFileArguments(entries, path);
            for (const auto& command : commands) {
                result = provider->git(gitArguments(command), root, gitWorker_->cancellation());
                if (result.code) break;
            }
        } catch (const std::exception& error) { result.code = 1; result.error = wide(error.what()); }
        gitWorker_->complete([this, generation, name, code = result.code, error = result.error] {
            gitDiscardPending_ = false;
            if (generation != generation_) return;
            filesDirty_ = fileDirty_ = true;
            refresh(false);
            status(code ? L"Discard failed: " + error : L"Discard completed in " + name);
        });
    });
}
void ProjectRuntime::Impl::stashGitChanges(TreeItem item) {
    if (updatingGitFiles_ || gitStagePending_ || gitDiscardPending_ || gitStashPending_ || gitCommitPending_ || renamePending_ || pastePending_ || createPending_ || !git_) return;
    if (root_.wsl() && (!connected_ || provider_->state() != ConnectionState::Ready)) { status(L"Reconnect WSL before stashing changes."); return; }
    const auto source = sourceNode(item);
    if (!source) return;
    const auto& node = *source;
    if (!node.group || !changes_.child(item) || node.repository >= git_->repositories.size()) return;
    const auto& repo = *git_->repositories[node.repository];
    if (!repo.error.empty()) return;
    if (std::any_of(tabs_.begin(), tabs_.end(), [](const Tab& tab) { return tab.buffer && tab.buffer->saving; })) {
        status(L"Wait for file saves to finish before stashing changes."); return;
    }
    const auto root = repo.root; const auto name = repositoryLabel(root);
    const auto provider = provider_; const auto generation = generation_;
    gitStashPending_ = true;
    const bool staged = node.staged;
    status((staged ? L"Stashing staged changes in " : L"Stashing unstaged changes in ") + name + L"…");
    gitWorker_->submit(staged ? L"git-stash-staged" : L"git-stash-unstaged", [this, root, provider, generation, staged] {
        auto result = provider->git({L"git.exe", L"--no-optional-locks", L"rev-parse", L"--show-toplevel"}, root, gitWorker_->cancellation());
        if (!result.code && pathKey(root.at(utf8(trimmed(result.output)))) != pathKey(root)) {
            result.code = 1; result.error = L"The Git repository changed. Refresh before stashing changes.";
        }
        if (!result.code) result = provider->git(gitArguments(gitStatusArguments()), root, gitWorker_->cancellation());
        if (!result.code) try {
            const auto entries = parseGitStatus(result.output);
            const auto arguments = staged ? gitStashStagedArguments(entries) : gitStashUnstagedArguments(entries);
            if (arguments.empty()) result.output = staged ? "No staged changes to stash." : "No unstaged changes to stash.";
            else result = provider->git(gitArguments(arguments), root, gitWorker_->cancellation());
        } catch (const std::exception& error) { result.code = 1; result.error = wide(error.what()); }
        gitWorker_->complete([this, generation, code = result.code, error = result.error, output = result.output] {
            gitStashPending_ = false;
            if (generation != generation_) return;
            filesDirty_ = fileDirty_ = true;
            refresh(false);
            status(code ? L"Stash failed: " + error : L"Stash: " + trimmed(output));
        });
    });
}
void ProjectRuntime::Impl::commitGitChanges(const ResourceId& root, std::wstring message, bool amend) {
    if (gitCommitPending_ || gitStagePending_ || gitDiscardPending_ || gitStashPending_ || renamePending_ || pastePending_ || createPending_) {
        status(L"Wait for the current operation to finish before committing."); return;
    }
    if (root_.wsl() && (!connected_ || provider_->state() != ConnectionState::Ready)) { status(L"Reconnect WSL before committing."); return; }
    if (!git_ || std::none_of(git_->repositories.begin(), git_->repositories.end(), [&](const auto& repo) { return repo->root == root && repo->error.empty(); })) return;
    if (std::any_of(tabs_.begin(), tabs_.end(), [](const Tab& tab) { return tab.buffer && tab.buffer->saving; })) {
        status(L"Wait for file saves to finish before committing."); return;
    }
    const auto provider = provider_; const auto generation = generation_;
    gitCommitPending_ = true; gitCommit_.busy(true);
    status((amend ? L"Amending the last commit in " : L"Committing staged changes in ") + repositoryLabel(root) + L"…");
    gitWorker_->submit(L"git-commit", [this, root, provider, generation, message = std::move(message), amend] {
        // Do not let a removed .git redirect a commit into an ancestor repository.
        auto result = provider->git({L"git.exe", L"--no-optional-locks", L"rev-parse", L"--show-toplevel"}, root, gitWorker_->cancellation());
        if (!result.code && pathKey(root.at(utf8(trimmed(result.output)))) != pathKey(root)) {
            result.code = 1; result.error = L"The Git repository changed. Refresh before committing.";
        }
        if (!result.code) result = provider->git(gitArguments(gitStatusArguments()), root, gitWorker_->cancellation());
        if (!result.code) try {
            const auto arguments = gitCommitArguments(parseGitStatus(result.output), utf8(message), amend);
            result = provider->git(gitArguments(arguments), root, gitWorker_->cancellation());
        } catch (const std::exception& error) { result.code = 1; result.error = wide(error.what()); }
        gitWorker_->complete([this, root, generation, message, amend, code = result.code, error = result.error, output = result.output] {
            gitCommitPending_ = false; gitCommit_.busy(false);
            if (generation != generation_) return;
            if (!code) gitCommit_.committed(root, message);
            refresh(false);
            status(code ? L"Commit failed: " + (error.empty() ? trimmed(output) : error) :
                (amend ? L"Amended the last commit in " : L"Committed staged changes in ") + repositoryLabel(root));
        });
    });
}
HistoryNode* ProjectRuntime::Impl::historyNode(TreeItem item) const {
    const auto value = changes_.item(item); return value ? reinterpret_cast<HistoryNode*>(value->data) : nullptr;
}
TreeItem ProjectRuntime::Impl::insertHistory(TreeItem parent, std::wstring text, HistoryNode node, bool expandable, COLORREF color) {
    if (node.root.empty()) if (const auto n = historyNode(parent)) node.root = n->root;
    auto data = std::make_unique<HistoryNode>(std::move(node));
    const auto item = changes_.insert(parent, std::move(text), expandable, reinterpret_cast<uintptr_t>(data.get()), color);
    if (item) data.release();
    return item;
}
void ProjectRuntime::Impl::refreshBranches() {
    const auto selected = selectedRepository();
    if (!selected || (root_.wsl() && !connected_)) return;
    const auto workspace = git_; const auto generation = generation_, request = ++branchRequest_;
    const auto selectedRoot = selected->root;
    branchesLoading_ = true;
    gitWorker_->submit(L"branches", [this, workspace, generation, request, selectedRoot] {
        struct Listing { ResourceId root; std::wstring branch, error; std::vector<GitBranch> refs; };
        std::vector<Listing> listings;
        for (const auto& repo : workspace->repositories) {
            if (*gitWorker_->cancellation()) return;
            // Source Control shows one repository; the others have their own buttons.
            if (pathKey(repo->root) != pathKey(selectedRoot)) continue;
            Listing listing{repo->root, repo->branch, repo->error, {}};
            if (listing.error.empty()) {
                auto result = provider_->git({L"git.exe", L"--no-optional-locks", L"for-each-ref", L"--sort=refname",
                    L"--format=%(refname)%00%(refname:short)%00%(objectname)%00%(HEAD)", L"refs/heads", L"refs/remotes"}, repo->root, gitWorker_->cancellation());
                listing.refs = parseGitBranches(result.output);
                if (result.code) listing.error = result.error;
                // Detached HEAD remains browsable even without a branch.
                if (!result.code && std::none_of(listing.refs.begin(), listing.refs.end(), [](const GitBranch& ref) { return ref.current; })) {
                    auto head = provider_->git({L"git.exe", L"rev-parse", L"--verify", L"HEAD"}, repo->root, gitWorker_->cancellation());
                    if (!head.code) listing.refs.insert(listing.refs.begin(), {"HEAD", "HEAD (detached)", utf8(trimmed(head.output)), true});
                    else {
                        auto symbolic = provider_->git({L"git.exe", L"--no-optional-locks", L"symbolic-ref", L"-q", L"HEAD"}, repo->root, gitWorker_->cancellation());
                        if (!symbolic.code) listing.refs.insert(listing.refs.begin(), {utf8(trimmed(symbolic.output)), utf8(listing.branch), {}, true});
                    }
                }
            }
            listings.push_back(std::move(listing));
        }
        gitWorker_->complete([this, generation, request, listings = std::move(listings)] {
            if (generation != generation_ || request != branchRequest_) return;
            branchesLoading_ = false; branchError_.clear();
            const bool multiple = listings.size() > 1;
            bool sourceChanged = !branchesLoaded_ || multiple != branchRepositories_;
            Tree::Batch batch(changes_);
            if (multiple != branchRepositories_) { changes_.clear(); branchesLoaded_ = false; branchRepositories_ = multiple; }
            std::map<std::string, TreeItem> repositories;
            if (multiple) for (auto item = changes_.child(); item; item = changes_.next(item)) if (const auto n = historyNode(item)) repositories[n->root.key()] = item;
            for (const auto& listing : listings) {
                TreeItem parent = 0; bool fresh = !branchesLoaded_;
                if (multiple) {
                    const auto found = repositories.find(listing.root.key());
                    if (found != repositories.end()) { parent = found->second; repositories.erase(found); }
                    else {
                        HistoryNode node{HistoryKind::Repository, {}, {}, {}}; node.root = listing.root;
                        parent = insertHistory(0, L"", std::move(node), true, accent); fresh = true;
                    }
                    changes_.label(parent, repositoryLabel(listing.root) + L" · " + listing.branch, accent);
                }
                std::map<std::string, TreeItem> existing; TreeItem compare = 0;
                for (auto item = changes_.child(parent); item;) {
                    const auto next = changes_.next(item); const auto n = historyNode(item);
                    if (n && n->kind == HistoryKind::Branch && pathKey(n->root) == pathKey(listing.root)) existing[n->ref] = item;
                    else if (n && n->kind == HistoryKind::Compare && pathKey(n->root) == pathKey(listing.root) && !compare) compare = item;
                    else changes_.erase(item);
                    item = next;
                }
                if (!listing.error.empty()) {
                    // Keep an error local to its repository; siblings remain usable.
                    for (const auto& stale : existing) changes_.erase(stale.second);
                    if (multiple) insertHistory(parent, L"Git unavailable: " + listing.error, {HistoryKind::Message, {}, {}, {}}, false, muted);
                    else branchError_ = listing.error;
                } else {
                    if (!compare) {
                        HistoryNode node{HistoryKind::Compare, {}, {}, {}}; node.root = listing.root; node.diffKind = GitDiffKind::Compare;
                        insertHistory(parent, L"Compare…", std::move(node), true, accent);
                    }
                    for (const auto& ref : listing.refs) {
                        const auto found = existing.find(ref.ref);
                        const auto text = (ref.current ? L"● " : L"") + wide(ref.name);
                        if (found == existing.end()) {
                            HistoryNode node{HistoryKind::Branch, ref.ref, ref.tip, {}}; node.root = listing.root; node.current = ref.current;
                            sourceChanged = sourceChanged || ref.current;
                            const auto item = insertHistory(parent, text, std::move(node), true, ref.current ? accent : foreground);
                            if (ref.current) changes_.expand(item, !collapsedGitPaths_.count(L"branch:" + pathKey(listing.root) + L"\n" + wide(ref.ref)));
                        } else {
                            const auto item = found->second; auto n = historyNode(item);
                            changes_.label(item, text, ref.current ? accent : foreground);
                            const bool becameCurrent = ref.current && !n->current;
                            sourceChanged = sourceChanged || n->current != ref.current; n->current = ref.current;
                            if (n->revision != ref.tip || (n->loading && n->generation != generation_)) {
                                n->revision = ref.tip; n->loaded = n->loading = false; n->count = 0;
                                clearHistoryChildren(item);
                                if (changes_.item(item)->expanded) requestHistory(item);
                            }
                            if (becameCurrent) changes_.expand(item, true);
                            existing.erase(found);
                        }
                    }
                    for (const auto& stale : existing) changes_.erase(stale.second);
                    if (multiple && listing.refs.empty()) insertHistory(parent, L"No branches or commits yet.", {HistoryKind::Message, {}, {}, {}}, false, muted);
                    changes_.sort(parent, [](uintptr_t a, uintptr_t b) {
                        const auto x = reinterpret_cast<HistoryNode*>(a), y = reinterpret_cast<HistoryNode*>(b);
                        if ((x->kind == HistoryKind::Compare) != (y->kind == HistoryKind::Compare)) return x->kind == HistoryKind::Compare;
                        return x->current != y->current ? x->current : x->ref < y->ref;
                    });
                }
                if (multiple && fresh) changes_.expand(parent, !collapsedGitPaths_.count(L"repository:" + pathKey(listing.root) + L"\n"));
            }
            for (const auto& stale : repositories) changes_.erase(stale.second);
            branchesLoaded_ = true;
            if (sourceChanged) updateGitFiles(); else layout(false);
        });
    });
}
void ProjectRuntime::Impl::chooseComparison(TreeItem item, std::optional<QuickOpenItem> source) {
    const auto node = historyNode(item);
    if (!node || node->kind != HistoryKind::Compare || !provider_ || (root_.wsl() && !connected_)) return;
    const auto root = node->root; const auto generation = generation_;
    const auto provider = provider_;
    quickOpen_.close();
    comparePicker_.setPicker(source ? L"Compare: Select target · " + source->label + L" → …" : L"Compare: Select source", [provider, root](const std::string& query, const std::atomic<bool>* cancelled) {
        const auto revisions = gitSearchRevisions(query, [&](const auto& args) -> std::optional<std::string> {
            const auto result = provider->git(gitArguments(args), root, cancelled);
            return result.code ? std::nullopt : std::optional<std::string>(result.output);
        });
        std::vector<QuickOpenItem> items;
        for (const auto& revision : revisions) items.push_back({revision.ref, wide(revision.label), wide(revision.description)});
        return items;
    });
    comparePicker_.picked = [this, item, generation, root, source](const QuickOpenItem& choice) {
        const auto node = historyNode(item);
        if (generation != generation_ || !node || node->kind != HistoryKind::Compare || pathKey(node->root) != pathKey(root)) return;
        if (!source) { chooseComparison(item, choice); return; }
        const bool mergeBase = !node->comparison || node->comparison->mergeBase;
        node->comparison = std::make_shared<GitComparison>(GitComparison{source->id, choice.id, utf8(source->label), utf8(choice.label), mergeBase, 0});
        requestComparison(item);
    };
    comparePicker_.show();
}
void ProjectRuntime::Impl::chooseFileComparison() {
    saveTab();
    if (activeTab_ >= tabs_.size() || !tabs_[activeTab_].terminalId.empty() || tabs_[activeTab_].diff || !tabs_[activeTab_].buffer) return;
    const auto path = tabs_[activeTab_].path; const auto generation = generation_;
    quickOpen_.chooseFile(L"Compare " + path.filename().native() + L" with ...", path, [this, path, generation](const ResourceId& comparison) {
        if (generation != generation_ || pathKey(path) == pathKey(comparison) || !root_.contains(comparison)) return;
        endTabDrag(); saveTab();
        Tab target; target.path = path; target.comparePath = comparison; target.diff = true;
        const auto index = openEditorFilePreview(tabs_, std::move(target), dock_, focusedGroup_);
        if (index >= tabs_.size()) { status(L"Cannot open diff: too many tab groups."); return; }
        focusedGroup_ = tabs_[index].group;
        for (auto& tab : tabs_) if (tab.group == focusedGroup_) tab.displayed = false;
        tabs_[index].displayed = true; activeTab_ = index; layout(); loadTab(); SetFocus(selectedWindow());
        recordEditorNavigation();
    });
}
void ProjectRuntime::Impl::clearComparison(TreeItem item) {
    const auto node = historyNode(item); if (!node || node->kind != HistoryKind::Compare) return;
    comparePicker_.close(false);
    const auto root = node->root; const auto revision = node->revision;
    // Dropping the request's identity also rejects any in-flight completion.
    node->comparison.reset(); node->loading = node->loaded = false; node->revision.clear(); node->files.clear();
    {
        Tree::Batch batch(changes_);
        changes_.select(item, false); changes_.clearChildren(item); changes_.expand(item, false);
        changes_.label(item, L"Compare…", accent);
    }
    if (!revision.empty()) {
        const auto prefix = gitVisibilityPrefix(root, GitDiffKind::Compare, revision);
        for (auto* paths : {&collapsedGitPaths_, &hiddenGitFiles_})
            for (auto it = paths->begin(); it != paths->end();) {
                if (it->compare(0, prefix.size(), prefix) == 0) it = paths->erase(it); else ++it;
            }
        std::vector<size_t> closing;
        for (size_t i = 0; i < tabs_.size(); ++i) if (tabs_[i].diffKind == GitDiffKind::Compare && tabs_[i].revision == revision && pathKey(tabs_[i].gitRoot) == pathKey(root)) {
            tabs_[i].pinned = false; closing.push_back(i);
        }
        closeTabs(closing);
    }
    SetFocus(gitTree_); status(L"Comparison cleared");
}
void ProjectRuntime::Impl::requestComparison(TreeItem item, bool open) {
    const auto node = historyNode(item); if (!node || !node->comparison) return;
    const auto comparison = node->comparison; const auto request = ++comparison->request;
    const auto settings = *comparison; const auto root = node->root; const auto generation = generation_; const auto provider = provider_;
    node->loading = true; node->loaded = false; node->files.clear();
    changes_.label(item, L"Compare · " + wide(settings.baseName) + L" → " + wide(settings.headName), accent);
    updateCommitFiles(item); changes_.expand(item, true);
    gitWorker_->submit(L"compare:" + std::to_wstring(item), [this, item, comparison, request, settings, root, generation, provider, open] {
        std::string base, head, range; std::vector<GitCommitFile> files; std::wstring error;
        try {
            const GitBaseRun run = [&](const auto& args) -> std::optional<std::string> {
                const auto result = provider->git(gitArguments(args), root, gitWorker_->cancellation());
                return result.code ? std::nullopt : std::optional<std::string>(result.output);
            };
            const auto resolvedBase = gitResolveRevision(settings.baseRef, run), resolvedHead = gitResolveRevision(settings.headRef, run);
            if (!resolvedBase || !resolvedHead) error = L"The selected branch, tag or commit is unavailable. Click Compare to select again.";
            else {
                base = *resolvedBase; head = *resolvedHead; range = gitCompareRange(base, head, settings.mergeBase);
                const auto result = provider->git(gitArguments(gitCompareFilesArguments(range)), root, gitWorker_->cancellation());
                if (result.code) error = result.error.empty() ? L"Cannot compare these revisions. Try Two revisions mode if they have no common ancestor." : result.error;
                else files = parseGitCommitFiles(result.output);
            }
        } catch (const std::exception& failure) { error = wide(failure.what()); }
        gitWorker_->complete([this, item, comparison, request, root, generation, base, head, range, files = std::move(files), error, open] {
            if (generation != generation_) return;
            const auto node = historyNode(item);
            if (!node || node->comparison != comparison || comparison->request != request || pathKey(node->root) != pathKey(root)) return;
            node->loading = false; node->loaded = error.empty();
            if (error.empty()) { node->revision = range; comparison->baseRef = base; comparison->headRef = head; }
            for (auto& file : files) {
                if (root.wsl() && (!validUtf8(file.path) || !validUtf8(file.previousPath))) { status(L"Some comparison filenames are not UTF-8 and cannot be opened."); continue; }
                if (node->files.size() >= maxTreeNodes) { status(L"Comparison limited to 50,000 files."); break; }
                node->files.push_back(std::move(file));
            }
            updateCommitFiles(item);
            if (!error.empty()) { insertHistory(item, error, {HistoryKind::Message, {}, {}, {}}, false, muted); status(L"Git comparison failed: " + error); return; }
            if (open) { openGitDiff(root, GitDiffKind::Compare, range, true, root); SetFocus(selectedWindow()); }
        });
    });
}
void ProjectRuntime::Impl::requestHistory(TreeItem item, bool more) {
    auto n = historyNode(item);
    if (n && n->loading && n->generation != generation_) n->loading = false;
    if (!n || n->loading || (n->loaded && !more) || !git_ || n->root.empty()) return;
    if (n->kind != HistoryKind::Branch && n->kind != HistoryKind::Commit) return;
    if (n->kind == HistoryKind::Branch && n->revision.empty()) {
        n->loaded = true; return;
    }
    n->loading = true; n->generation = generation_;
    const auto kind = n->kind; const auto revision = n->revision; const auto count = n->count;
    const auto root = n->root; const auto generation = generation_;
    {
        Tree::Batch batch(changes_);
        if (!more) clearHistoryChildren(item);
        else for (auto child = changes_.child(item); child;) {
            const auto next = changes_.next(child); const auto value = historyNode(child);
            if (value && (value->kind == HistoryKind::More || value->kind == HistoryKind::Message)) changes_.erase(child);
            child = next;
        }
        insertHistory(item, L"Loading…", {HistoryKind::Message, {}, {}, {}}, false, muted);
    }
    gitWorker_->submit(L"history:" + std::to_wstring(item), [this, item, kind, revision, count, root, generation] {
        const auto args = kind == HistoryKind::Branch ? gitLogArguments(revision, count) : gitCommitFilesArguments(revision);
        auto result = provider_->git(gitArguments(args), root, gitWorker_->cancellation());
        auto commits = kind == HistoryKind::Branch ? parseGitCommits(result.output) : std::vector<GitCommit>{};
        auto files = kind == HistoryKind::Commit ? parseGitCommitFiles(result.output) : std::vector<GitCommitFile>{};
        const auto error = result.error; const auto code = result.code;
        gitWorker_->complete([this, item, kind, revision, count, root, generation, commits = std::move(commits), files = std::move(files), code, error] {
            if (generation != generation_) return;
            auto n = historyNode(item); if (!n || n->revision != revision || pathKey(n->root) != pathKey(root)) return;
            n->loading = false; n->loaded = code == 0;
            Tree::Batch batch(changes_);
            for (auto child = changes_.child(item); child;) {
                const auto next = changes_.next(child); const auto value = historyNode(child);
                if (value && value->kind == HistoryKind::Message) changes_.erase(child);
                child = next;
            }
            if (code) {
                insertHistory(item, L"Load failed — click to retry", {HistoryKind::More, {}, revision, {}}, false, muted);
                status(L"Git history: " + error); return;
            }
            if (kind == HistoryKind::Branch) {
                const size_t length = std::min(commits.size(), gitCommitPageSize);
                for (size_t i = 0; i < length; ++i) {
                    const auto& commit = commits[i];
                    const auto text = wide(commit.shortHash + "  " + commit.subject + "  ·  " + commit.author + "  ·  " + commit.date.substr(0, 10));
                    HistoryNode node{HistoryKind::Commit, {}, commit.hash, {}};
                    node.message = wide(commit.message);
                    insertHistory(item, text, std::move(node), true);
                }
                n->count = count + length;
                if (commits.size() > gitCommitPageSize) insertHistory(item, L"Load 50 more commits…", {HistoryKind::More, {}, revision, {}}, false, accent);
                else if (!n->count) insertHistory(item, L"No commits.", {HistoryKind::Message, {}, {}, {}}, false, muted);
            } else {
                n->files.clear();
                for (auto& file : files) {
                    if (root.wsl() && (!validUtf8(file.path) || !validUtf8(file.previousPath))) { status(L"Some commit filenames are not UTF-8 and cannot be opened."); continue; }
                    if (n->files.size() >= maxTreeNodes) { status(L"Commit file tree limited to 50,000 files."); break; }
                    n->files.push_back(std::move(file));
                }
                updateCommitFiles(item);
            }
        });
    });
}
void ProjectRuntime::Impl::updateCommitFiles(TreeItem item) {
    const auto n = historyNode(item); if (!n || (n->kind != HistoryKind::Commit && n->kind != HistoryKind::Compare)) return;
    // Keep the selected file when switching between its folder and path layouts.
    const auto selected = historyNode(changes_.selection());
    auto ancestor = changes_.selection();
    while (ancestor && ancestor != item) ancestor = changes_.item(ancestor)->parent;
    const auto selectedPath = ancestor == item && selected && selected->kind == HistoryKind::File ? selected->path : ResourceId{};
    Tree::Batch batch(changes_); changes_.clearChildren(item);
    if (n->kind == HistoryKind::Compare && n->comparison) {
        insertHistory(item, L"Swap source and target", {HistoryKind::CompareSwap, {}, {}, {}}, false, accent);
        insertHistory(item, n->comparison->mergeBase ? L"Mode: Merge changes · click to switch" : L"Mode: Two revisions · click to switch", {HistoryKind::CompareMode, {}, {}, {}}, false, accent);
        if (n->loading) { insertHistory(item, L"Loading comparison…", {HistoryKind::Message, {}, {}, {}}, false, muted); return; }
        if (!n->loaded) return;
    }
    std::vector<std::wstring> paths;
    for (const auto& file : n->files) paths.push_back(wide(file.path));
    const auto nodes = buildGitChanges(paths, gitTreeView_); std::vector<TreeItem> items;
    for (const auto& value : nodes) {
        const auto parent = value.parent == noGitChange ? item : items[value.parent];
        const auto offset = value.parent == noGitChange ? 0 : nodes[value.parent].path.size() + 1;
        const auto path = n->root / std::string_view(utf8(value.path));
        HistoryNode node{value.directory() ? HistoryKind::Directory : HistoryKind::File, {}, n->revision, path}; node.diffKind = n->diffKind;
        const auto child = insertHistory(parent, value.path.substr(offset), std::move(node), value.directory(),
            value.directory() ? foreground : stateColor(static_cast<wchar_t>(n->files[value.entry].state)));
        items.push_back(child);
        if (value.directory()) changes_.expand(child, !collapsedGitPaths_.count(gitVisibilityPrefix(n->root, n->diffKind, n->revision) + value.path));
        if (!selectedPath.empty() && path == selectedPath) changes_.select(child, false);
    }
    if (paths.empty()) insertHistory(item, L"No changed files.", {HistoryKind::Message, {}, {}, {}}, false, muted);
}
void ProjectRuntime::Impl::openHistory(TreeItem item) {
    const auto n = historyNode(item); if (!n) return;
    if (n->kind == HistoryKind::File) openGitDiff(n->path, n->diffKind, n->revision, false, n->root);
    else if (n->kind == HistoryKind::Compare) chooseComparison(item);
    else if (n->kind == HistoryKind::CompareSwap || n->kind == HistoryKind::CompareMode) {
        const auto parent = changes_.item(item)->parent; const auto compare = historyNode(parent);
        if (!compare || !compare->comparison) return;
        if (n->kind == HistoryKind::CompareSwap) {
            std::swap(compare->comparison->baseRef, compare->comparison->headRef);
            std::swap(compare->comparison->baseName, compare->comparison->headName);
        } else compare->comparison->mergeBase = !compare->comparison->mergeBase;
        requestComparison(parent);
    }
    else if (n->kind == HistoryKind::More) {
        const auto value = changes_.item(item); if (value) requestHistory(value->parent, true);
    } else if (n->kind == HistoryKind::Branch || n->kind == HistoryKind::Commit) {
        if (!changes_.item(item)->expanded) changes_.expand(item, true);
        else requestHistory(item);
    }
}
void ProjectRuntime::Impl::openWithDefaultApp(ResourceId resource) {
    if (resource.wsl()) { status(L"Open this file from the WSL terminal with the application you want to use."); return; }
    const auto path = resource.local();
    const auto directory = path.parent_path();
    SHELLEXECUTEINFOW execute{}; execute.cbSize = sizeof(execute);
    execute.fMask = SEE_MASK_FLAG_NO_UI | SEE_MASK_NOASYNC;
    execute.hwnd = window_; execute.lpFile = path.c_str(); execute.lpDirectory = directory.c_str(); execute.nShow = SW_SHOWNORMAL;
    if (!ShellExecuteExW(&execute)) {
        const auto error = winError();
        MessageBoxW(window_, (path.native() + L"\n\n" + error).c_str(), L"Poppy — Open with Default Application", MB_OK | MB_ICONWARNING);
    }
}
void ProjectRuntime::Impl::revealInFileExplorer(ResourceId resource) {
    if (resource.empty()) return;
    auto path = resource.native();
    if (resource.wsl()) {
        // A POSIX backslash is part of a name, not a UNC path separator.
        if (!resource.is_absolute() || path.find(L'\\') != path.npos) {
            MessageBoxW(window_, L"This WSL path cannot be represented in File Explorer.", L"Poppy — Reveal in File Explorer", MB_OK | MB_ICONWARNING);
            return;
        }
        std::replace(path.begin(), path.end(), L'/', L'\\');
        path = L"\\\\wsl.localhost\\" + wide(resource.location().distro) + path;
    } else {
        // Tab paths can mix separators (for example "D:\\repo/src/file"), and
        // SHParseDisplayName rejects forward slashes with E_INVALIDARG.
        path = resource.lexically_normal().make_preferred().native();
    }
    PIDLIST_ABSOLUTE item = nullptr;
    auto result = SHParseDisplayName(path.c_str(), nullptr, &item, 0, nullptr);
    // Let the Windows shell open explorer.exe and select the item without
    // passing filenames through Explorer's command-line parser.
    if (SUCCEEDED(result)) result = SHOpenFolderAndSelectItems(item, 0, nullptr, 0);
    CoTaskMemFree(item);
    if (FAILED(result)) {
        MessageBoxW(window_, (path + L"\n\n" + winError(static_cast<DWORD>(result))).c_str(), L"Poppy — Reveal in File Explorer", MB_OK | MB_ICONWARNING);
    }
}
void ProjectRuntime::Impl::status(std::wstring message) { status_ = std::move(message); if (active_) statusBar_.message(status_); }
void ProjectRuntime::Impl::updateStatusBar() {
    if (!active_) return;
    // With several repositories, describe the one chosen in the activity bar.
    const auto repo = selectedRepository();
    const auto repoName = repo && git_->repositories.size() > 1 ? repositoryLabel(repo->root) + L": " : std::wstring{};
    const std::wstring gitLabel = !git_ ? L"Git" : !git_->error.empty() ? L"Git unavailable" : !repo ? L"No Git repository" :
        !repo->error.empty() ? repoName + L"Git unavailable" :
        repoName + repo->branch + L"  ·  " + groupedCount(repo->changed) + L" changed  ·  " + groupedCount(repo->untracked) + L" untracked";
    std::vector<LimitStatus> limits;
    if (!root_.empty()) {
        if (root_.wsl()) { limits.push_back(watchLimitStatus(watchUsage_)); limits.push_back(fileLimitStatus(quickOpen_.index(), quickOpen_.indexing())); }
        limits.push_back(treeLimitStatus(nodes_.size(), maxTreeNodes, maxEntries, partialFolders_));
    }
    statusBar_.editor(viewer().textStatus());
    statusBar_.update(gitLabel, std::move(limits)); statusBar_.message(status_);
}
void ProjectRuntime::Impl::chooseFolder() {
    if (owner_ && owner_->chooseProject) { owner_->chooseProject(); return; }
    IFileOpenDialog* dialog = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog)))) return;
    DWORD options = 0; dialog->GetOptions(&options); dialog->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST); dialog->SetTitle(L"Open workspace folder");
    if (SUCCEEDED(dialog->Show(window_))) {
        IShellItem* item = nullptr;
        if (SUCCEEDED(dialog->GetResult(&item))) {
            PWSTR path = nullptr; if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) { if (owner_ && owner_->openFolder) owner_->openFolder(fs::path(path)); CoTaskMemFree(path); } item->Release();
        }
    }
    dialog->Release();
}
Node* ProjectRuntime::Impl::node(TreeItem item) const { const auto value = explorer_.item(item); return value ? reinterpret_cast<Node*>(value->data) : nullptr; }
wchar_t ProjectRuntime::Impl::stateFor(const ResourceId& path) const {
    if (!git_) return 0;
    const auto direct = git_->states.find(pathKey(path));
    return direct != git_->states.end() ? direct->second : 0;
}
void ProjectRuntime::Impl::updateLabel(TreeItem item) {
    const auto n = node(item); if (!n) return;
    std::wstring text = n->unsupported ? n->label + L"  [unsupported encoding]" : n->path.filename().empty() ? n->path.native() : n->path.filename().native();
    if (n->directory && n->reparse) text += L"  [link]";
    const auto state = stateFor(n->path);
    const auto path = "/" + n->path.generic_u8string() + "/";
    const bool gitMetadata = path.find("/.git/") != std::string::npos;
    explorer_.label(item, std::move(text), n->ignored || gitMetadata ? muted : state ? stateColor(state) : foreground);
}
bool ProjectRuntime::Impl::canPasteImage(TreeItem item) const {
    const auto n = node(item ? item : rootItem_);
    if (!n || n->unsupported || pastePending_ || createPending_ || renamePending_ || gitDiscardPending_ || gitStashPending_ || gitCommitPending_ || (n->directory && n->reparse)) return false;
    return !root_.wsl() || (connected_ && provider_->state() == ConnectionState::Ready);
}
bool ProjectRuntime::Impl::canCreateItem(TreeItem item) const {
    const auto n = node(item);
    return n && n->directory && canPasteImage(item);
}
void ProjectRuntime::Impl::newFile() {
    const auto selected = explorer_.selection();
    auto parent = selected;
    if (const auto n = node(parent)) {
        if (!n->directory) parent = explorer_.item(parent)->parent;
    } else parent = rootItem_;
    if (!canCreateItem(parent)) return;
    quickOpen_.close();
    // CONTEXT can show the new item only inside .context.
    if (!sidebarVisible_ || activeSidebar_ != Sidebar::Context || !inContextFolder(parent)) selectSidebar(Sidebar::Explorer);
    pendingExplorerFile_.clear();
    explorer_.createItem(parent, false, node(selected) ? selected : parent);
}
void ProjectRuntime::Impl::createItem(TreeItem parent, const std::wstring& name, bool directory) {
    if (!canCreateItem(parent)) return;
    const auto title = directory ? L"Poppy — New Folder" : L"Poppy — New File";
    std::wstring error;
    const auto path = parseCreationPath(name, directory, root_.wsl(), error);
    if (!path) {
        MessageBoxW(window_, error.c_str(), title, MB_OK | MB_ICONWARNING); return;
    }
    directory = path->directory;
    const auto folder = node(parent)->path;
    auto destination = folder;
    std::vector<ResourceId> parents;
    for (const auto& component : path->components) { parents.push_back(destination); destination = destination / component; }
    createPending_ = true; status(directory ? L"Creating folder…" : L"Creating file…");
    const auto generation = generation_; const auto provider = provider_;
    worker_->submit(L"create-item", [this, provider, folder, destination, parents, directory, generation] {
        std::wstring error;
        ResourceId createdRoot;
        try {
            for (size_t i = 1; i < parents.size() && error.empty(); ++i) {
                bool created = false; error = provider->createDirectory(parents[i], true, &created);
                if (created && createdRoot.empty()) createdRoot = parents[i];
            }
            if (error.empty()) error = directory ? provider->createDirectory(destination) : provider->createFile(destination, {});
            if (error.empty() && createdRoot.empty()) createdRoot = destination;
        }
        catch (const std::exception& failure) { error = wide(failure.what()); }
        worker_->complete([this, folder, destination, parents, directory, generation, error, createdRoot] {
            createPending_ = false; if (generation != generation_) return;
            if (!createdRoot.empty()) recordCreation(createdRoot, error.empty() ? destination : createdRoot);
            if (!error.empty()) {
                refresh(); status(L"Create failed");
                MessageBoxW(window_, (destination.native() + L"\n\n" + error).c_str(), directory ? L"Poppy — New Folder" : L"Poppy — New File", MB_OK | MB_ICONWARNING); return;
            }
            pendingTreeSelection_ = destination;
            for (const auto& path : parents) expandedPaths_[pathKey(path)] = path;
            for (const auto& pair : nodes_) if (const auto n = node(pair.second); n && pathKey(n->path) == pathKey(folder)) { explorer_.expand(pair.second, true); requestDirectory(pair.second); break; }
            refresh();
            if (!directory) openFile(destination);
            status(L"Created " + destination.filename().native());
            if (owner_ && owner_->changed) owner_->changed();
        });
    });
}
void ProjectRuntime::Impl::pasteImage(TreeItem item) {
    if (!canPasteImage(item)) return;
    const auto n = node(item ? item : rootItem_);
    const auto directory = n->directory ? n->path : n->path.parent_path();
    SYSTEMTIME now{}; GetLocalTime(&now);
    std::tm time{}; time.tm_year = now.wYear - 1900; time.tm_mon = now.wMonth - 1; time.tm_mday = now.wDay;
    time.tm_hour = now.wHour; time.tm_min = now.wMinute; time.tm_sec = now.wSecond;
    const auto destination = directory / pastedImageName(time);
    ClipboardImage image;
    try { image = readClipboardImage(window_); }
    catch (const std::exception& error) { MessageBoxW(window_, wide(error.what()).c_str(), L"Poppy — Paste Image", MB_OK | MB_ICONWARNING); return; }
    pastePending_ = true; status(L"Pasting image…");
    const auto generation = generation_; const auto provider = provider_;
    worker_->submit(L"paste-image", [this, provider, destination, directory, generation, image = std::move(image)] {
        std::wstring error;
        try { error = provider->createFile(destination, encodeClipboardPng(image)); }
        catch (const std::exception& failure) { error = wide(failure.what()); }
        worker_->complete([this, destination, directory, generation, error] {
            pastePending_ = false; if (generation != generation_) return;
            if (!error.empty()) {
                status(L"Paste Image failed");
                MessageBoxW(window_, (destination.native() + L"\n\n" + error).c_str(), L"Poppy — Paste Image", MB_OK | MB_ICONWARNING); return;
            }
            recordCreation(destination);
            pendingTreeSelection_ = destination;
            for (const auto& pair : nodes_) if (const auto current = node(pair.second); current && pathKey(current->path) == pathKey(directory)) { requestDirectory(pair.second); break; }
            refresh(); status(L"Created " + destination.filename().native());
            if (owner_ && owner_->changed) owner_->changed();
        });
    });
}
void ProjectRuntime::Impl::renameFile(TreeItem item, const std::wstring& name) {
    const auto n = node(item); if (!n || n->unsupported || item == rootItem_ || renamePending_ || pastePending_ || createPending_ || gitDiscardPending_ || gitStashPending_ || gitCommitPending_) return;
    if (root_.wsl() && (!connected_ || provider_->state() != ConnectionState::Ready)) { status(L"Reconnect WSL before renaming."); return; }
    std::wstring error = L"Enter a valid Linux filename (no /, NUL, . or ..; at most 255 UTF-8 bytes).";
    if (!(root_.wsl() ? validPosixName(utf8(name)) : validFileName(name, error))) { MessageBoxW(window_, error.c_str(), L"Poppy — Rename", MB_OK | MB_ICONWARNING); return; }
    relocateFile(item, n->path.parent_path() / name);
}
bool ProjectRuntime::Impl::canMoveFile(TreeItem item, TreeItem parent) const {
    const auto source = node(item), target = node(parent);
    return explorer_.canDrag && explorer_.canDrag(item) && source && target && target->directory && !target->reparse && !target->unsupported &&
        root_.contains(source->path) && root_.contains(target->path) && !source->path.contains(target->path) &&
        pathKey(source->path.parent_path()) != pathKey(target->path);
}
void ProjectRuntime::Impl::deleteItems(const std::vector<TreeItem>& items) {
    if (items.empty() || !std::all_of(items.begin(), items.end(), [this](TreeItem item) { return explorer_.canDelete(item); })) return;
    std::vector<ExplorerEdit> edits;
    std::vector<ResourceId> directories;
    for (const auto item : items) {
        const auto n = node(item);
        const auto source = n->path;
        if (n->directory && !n->reparse) directories.push_back(source);
        ExplorerEdit edit{source, root_.parent_path() / (L".poppy-undo-" + wide(newSessionId())), ExplorerEditKind::Delete, source};
        for (const auto& pair : expandedPaths_) if (source.contains(pair.second)) edit.expanded.push_back(pair.second);
        edits.push_back(std::move(edit));
    }
    if (directories.empty()) { executeExplorerBatch(std::move(edits)); return; }
    // Inspect disk contents even when the folder is collapsed or its tree is stale.
    // Keep resource snapshots across worker completions and the modal dialog.
    renamePending_ = true;
    status(L"Checking folders before deletion…");
    const auto generation = generation_;
    worker_->submit(L"explorer-delete-check", [this, edits = std::move(edits), directories = std::move(directories), generation]() mutable {
        ResourceId nonempty;
        std::wstring error;
        for (const auto& directory : directories) {
            try {
                const auto listing = provider_->listDirectory(directory, true);
                error = listing.error;
                if (error.empty() && (!listing.entries.empty() || listing.truncated)) { nonempty = directory; break; }
            } catch (const std::exception& failure) { error = wide(failure.what()); }
            if (!error.empty()) { error = directory.native() + L"\n\n" + error; break; }
        }
        worker_->complete([this, edits = std::move(edits), nonempty, error, generation]() mutable {
            if (generation != generation_) { renamePending_ = false; return; }
            if (!error.empty()) {
                status(L"Delete failed");
                MessageBoxW(window_, error.c_str(), L"Poppy — Delete", MB_OK | MB_ICONWARNING);
                renamePending_ = false; return;
            }
            if (!nonempty.empty()) {
                const auto content = L"The folder is not empty:\n\n" + nonempty.native() +
                    (edits.size() == 1 ? L"\n\nDelete this folder and its contents?" :
                        L"\n\nDelete all " + std::to_wstring(edits.size()) + L" selected items, including this folder and its contents?");
                const TASKDIALOG_BUTTON buttons[]{{IDCANCEL, L"Cancel"}, {IDOK, L"Delete"}};
                TASKDIALOGCONFIG dialog{};
                dialog.cbSize = sizeof(dialog); dialog.hwndParent = GetAncestor(window_, GA_ROOT);
                dialog.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | TDF_SIZE_TO_CONTENT;
                dialog.pszWindowTitle = L"Poppy — Delete"; dialog.pszMainIcon = TD_WARNING_ICON;
                dialog.pszMainInstruction = L"Delete selected items?"; dialog.pszContent = content.c_str();
                dialog.cButtons = 2; dialog.pButtons = buttons; dialog.nDefaultButton = IDCANCEL;
                int answer = IDCANCEL;
                const auto result = TaskDialogIndirect(&dialog, &answer, nullptr, nullptr);
                if (FAILED(result) || answer != IDOK || generation != generation_) {
                    renamePending_ = false; status(L"Delete cancelled"); return;
                }
            }
            renamePending_ = false;
            executeExplorerBatch(std::move(edits));
        });
    });
}
void ProjectRuntime::Impl::copyItems(const std::vector<TreeItem>& items, bool cut) {
    if (items.empty() || !std::all_of(items.begin(), items.end(), [this, cut](TreeItem item) { return cut ? explorer_.canDrag(item) : explorer_.canCopy(item); })) return;
    std::vector<ResourceId> paths;
    for (const auto item : items) paths.push_back(node(item)->path);
    if (!writeExplorerClipboard(window_, paths, cut)) {
        MessageBoxW(window_, L"Cannot write files to the clipboard.", L"Poppy — Clipboard", MB_OK | MB_ICONWARNING); return;
    }
    status(std::to_wstring(paths.size()) + (cut ? L" item(s) cut" : L" item(s) copied"));
}
void ProjectRuntime::Impl::pasteFiles(TreeItem item) {
    if (!explorer_.canPasteFiles(item)) return;
    pasteFiles(item, readExplorerClipboard(window_, root_));
}
void ProjectRuntime::Impl::pasteFiles(TreeItem item, ExplorerClipboard clipboard) {
    if (!canPasteImage(item) || gitStagePending_) return;
    if (clipboard.paths.empty()) return;
    const auto target = node(item ? item : rootItem_);
    if (!target) return;
    const auto directory = target->directory ? target->path : target->path.parent_path();
    const auto parentItem = target->directory ? (item ? item : rootItem_) : explorer_.item(item)->parent;
    if (!canCreateItem(parentItem)) return;
    std::vector<ExplorerEdit> edits;
    std::vector<ResourceId> copies;
    std::set<std::wstring> clipboardPaths, sources;
    for (auto& source : clipboard.paths) { source = source.lexically_normal(); clipboardPaths.insert(pathKey(source)); }
    for (const auto& source : clipboard.paths) {
        if (!canPasteExplorerResource(source, directory, clipboard.cut)) {
            const auto error = source.contains(directory) ? L"A folder cannot be pasted into itself or its descendants." :
                clipboard.cut && !source.sameAuthority(directory) ? L"Cut and paste requires the same Windows or WSL connection. Use Copy to copy Windows files into WSL." :
                L"Choose files from the same connection, or copy Windows files into WSL.";
            MessageBoxW(window_, error, L"Poppy — Paste", MB_OK | MB_ICONWARNING); return;
        }
        bool covered = false;
        for (auto parent = source.parent_path(); !parent.empty(); parent = parent.parent_path()) {
            if (clipboardPaths.count(pathKey(parent))) { covered = true; break; }
            if (parent == parent.parent_path()) break;
        }
        if (covered || !sources.insert(pathKey(source)).second) continue;
        if (clipboard.cut && pathKey(source.parent_path()) == pathKey(directory)) continue;
        const auto destination = directory / source.filename().native();
        if (clipboard.cut) edits.push_back({source, destination, ExplorerEditKind::Move});
        else {
            const auto backup = root_.parent_path() / (L".poppy-undo-" + wide(newSessionId()));
            edits.push_back({backup, destination, ExplorerEditKind::Create, destination}); copies.push_back(source);
        }
    }
    if (edits.empty()) return;
    expandedPaths_[pathKey(directory)] = directory;
    executeExplorerBatch(std::move(edits), std::move(copies), std::move(clipboard));
}
void ProjectRuntime::Impl::moveItems(const std::vector<TreeItem>& items, TreeItem parent) {
    if (items.empty() || !std::all_of(items.begin(), items.end(), [this, parent](TreeItem item) { return canMoveFile(item, parent); })) return;
    std::vector<ExplorerEdit> edits;
    for (const auto item : items) edits.push_back({node(item)->path, node(parent)->path / node(item)->path.filename().native(), ExplorerEditKind::Move});
    executeExplorerBatch(std::move(edits));
}
void ProjectRuntime::Impl::executeExplorerBatch(std::vector<ExplorerEdit> edits, std::vector<ResourceId> copies, ExplorerClipboard clipboard) {
    if (edits.empty()) return;
    saveTab(); endTabDrag(); renamePending_ = true;
    const std::wstring action = edits.front().kind == ExplorerEditKind::Delete ? L"Delete" : copies.empty() ? L"Move" : L"Paste";
    status(action + L" — " + std::to_wstring(edits.size()) + L" item(s)…");
    struct BufferVersion { ResourceId path; std::shared_ptr<EditBuffer> buffer; std::string baseline, version; };
    std::vector<BufferVersion> buffers;
    if (root_.wsl() && copies.empty()) for (const auto& edit : edits) if (edit.kind == ExplorerEditKind::Move)
        for (const auto& tab : tabs_) if (tab.buffer && edit.before.contains(tab.path))
            buffers.push_back({relocateResource(tab.path, edit.before, edit.after), tab.buffer, tab.buffer->baseline, {}});
    worker_->submit(L"explorer-batch", [this, edits = std::move(edits), copies = std::move(copies), clipboard = std::move(clipboard), action, buffers = std::move(buffers)]() mutable {
        std::wstring error;
        std::vector<ExplorerEdit> applied;
        std::map<std::wstring, std::set<std::wstring>> copyNames;
        std::set<std::wstring> copyDirectories;
        for (size_t i = 0; i < edits.size(); ++i) {
            auto edit = edits[i];
            try {
                if (!copies.empty()) {
                    // Pasting into the source folder creates a new sibling.
                    // Other name collisions report an error without overwriting.
                    if (pathKey(copies[i].parent_path()) == pathKey(edit.after.parent_path())) {
                        const auto key = pathKey(edit.after.parent_path());
                        if (!copyNames.count(key)) {
                            const auto listing = provider_->listDirectory(edit.after.parent_path());
                            if (!listing.error.empty()) throw std::runtime_error(utf8(listing.error));
                            auto& names = copyNames[key];
                            for (const auto& entry : listing.entries) {
                                names.insert(pathKey(entry.path));
                                if (entry.directory) copyDirectories.insert(pathKey(entry.path));
                            }
                        }
                        auto& existing = copyNames[key];
                        const bool directory = copyDirectories.count(pathKey(copies[i])) != 0;
                        const auto name = copies[i].filename().native(), extension = directory ? std::wstring{} : copies[i].extension().native();
                        const auto base = name.substr(0, name.size() - extension.size());
                        unsigned suffix = 1;
                        do {
                            edit.after = copies[i].parent_path() / (base + L" - Copy" + (suffix == 1 ? std::wstring{} : L" (" + std::to_wstring(suffix) + L")") + extension);
                            ++suffix;
                        } while (existing.count(pathKey(edit.after)));
                        existing.insert(pathKey(edit.after));
                        edit.selection = edit.after;
                    }
                    error = provider_->copyResource(copies[i], edit.after);
                } else error = provider_->renameResource(edit.before, edit.after);
            } catch (const std::exception& failure) { error = wide(failure.what()); }
            if (!error.empty()) { error = (copies.empty() ? edit.before : copies[i]).native() + L"\n\n" + error; break; }
            applied.push_back(std::move(edit));
        }
        for (auto& buffer : buffers) if (std::any_of(applied.begin(), applied.end(), [&](const ExplorerEdit& edit) { return edit.kind == ExplorerEditKind::Move && edit.after.contains(buffer.path); })) {
            try { const auto file = provider_->readFile(buffer.path); if (file.error.empty() && file.bytes == buffer.baseline) buffer.version = file.version; }
            catch (const std::exception&) { /* Preserve successful moves even if the version cannot be read. */ }
        }
        worker_->complete([this, applied = std::move(applied), error, action, clipboard = std::move(clipboard), buffers = std::move(buffers)] {
            renamePending_ = false;
            for (const auto& buffer : buffers) if (!buffer.version.empty() && buffer.buffer->baseline == buffer.baseline) buffer.buffer->fileVersion = buffer.version;
            if (!applied.empty()) {
                discardBackups(explorerHistory_.recordBatch(applied));
                applyExplorerBatch(applied, true);
                if (clipboard.cut && GetClipboardSequenceNumber() == clipboard.sequence) {
                    std::vector<ResourceId> remaining;
                    for (const auto& path : clipboard.paths) if (std::none_of(applied.begin(), applied.end(), [&](const ExplorerEdit& edit) { return edit.before.contains(path); })) remaining.push_back(path);
                    writeExplorerClipboard(window_, remaining, true);
                }
                if (owner_ && owner_->changed) owner_->changed();
            }
            if (!error.empty()) {
                status(action + L" failed");
                MessageBoxW(window_, error.c_str(), (L"Poppy — " + action).c_str(), MB_OK | MB_ICONWARNING);
            } else status(action + L" completed — " + std::to_wstring(applied.size()) + L" item(s)");
        });
    });
}
void ProjectRuntime::Impl::applyExplorerBatch(const std::vector<ExplorerEdit>& edits, bool redo) {
    if (edits.empty()) return;
    Tree::Batch batch(explorer_);
    pendingTreeSelections_.clear();
    std::map<std::wstring, TreeItem> items;
    for (const auto& pair : nodes_) if (const auto n = node(pair.second)) items[pathKey(n->path)] = pair.second;
    std::vector<ResourceId> selected;
    ++generation_; for (auto& serial : serial_) ++serial;
    for (auto& view : viewers_) view.cancelFileWindowRequest();
    for (const auto& edit : edits) {
        if (edit.kind == ExplorerEditKind::Move) {
            const auto source = redo ? edit.before : edit.after, destination = redo ? edit.after : edit.before;
            applyRelocation(source, destination, false); selected.push_back(destination);
        } else if (edit.restores(redo)) {
            for (const auto& path : edit.expanded) expandedPaths_[pathKey(path)] = path;
            selected.push_back(edit.selection.empty() ? edit.resource() : edit.selection);
        } else {
            const auto& resource = edit.resource();
            forgetExpanded(resource);
            const auto found = items.find(pathKey(resource));
            if (found != items.end()) explorer_.erase(found->second);
            pendingTreeSelection_ = resource.parent_path();
        }
    }
    for (const auto& pair : nodes_) if (auto n = node(pair.second)) n->loading = false;
    if (!selected.empty()) {
        pendingTreeSelection_.clear(); explorer_.select(0, false);
        for (const auto& path : selected) pendingTreeSelections_[pathKey(path)] = path;
        for (const auto& pair : nodes_) if (const auto n = node(pair.second); n && pendingTreeSelections_.erase(pathKey(n->path))) explorer_.addSelection(pair.second);
        explorer_.showSelection();
    } else {
        const auto found = items.find(pathKey(pendingTreeSelection_));
        if (found != items.end() && explorer_.item(found->second)) { explorer_.select(found->second, false); pendingTreeSelection_.clear(); }
    }
    if (!pendingTreeSelection_.empty()) selected.push_back(pendingTreeSelection_);
    for (const auto& selection : selected) for (auto path = selection.parent_path(); root_.contains(path); path = path.parent_path()) {
        expandedPaths_[pathKey(path)] = path;
        if (path == root_ || path == path.parent_path()) break;
    }
    layout(); refresh();
}
void ProjectRuntime::Impl::relocateFile(TreeItem item, const ResourceId& destination, TreeItem parent) {
    const auto n = node(item); if (!n) return;
    const auto source = n->path;
    if (source.native() == destination.native()) return;
    const bool moving = parent != 0;
    saveTab(); endTabDrag(); renamePending_ = true; status((moving ? L"Moving " : L"Renaming ") + source.filename().native() + L"…");
    const auto generation = generation_;
    struct RenamedBuffer { ResourceId path; std::shared_ptr<EditBuffer> buffer; std::string baseline, version; };
    std::vector<RenamedBuffer> buffers;
    if (root_.wsl()) for (const auto& tab : tabs_) if (tab.buffer && source.contains(tab.path)) buffers.push_back({relocateResource(tab.path, source, destination), tab.buffer, tab.buffer->baseline, {}});
    worker_->submit(L"rename", [this, source, destination, generation, moving, buffers = std::move(buffers)]() mutable {
        // Deliberately omit MOVEFILE_REPLACE_EXISTING: collisions must never overwrite.
        const auto error = provider_->renameResource(source, destination);
        if (error.empty()) for (auto& item : buffers) { const auto file = provider_->readFile(item.path); if (file.error.empty() && file.bytes == item.baseline) item.version = file.version; }
        worker_->complete([this, source, destination, generation, moving, error, buffers = std::move(buffers)] {
            renamePending_ = false; if (generation != generation_) return;
            if (!error.empty()) { status(moving ? L"Move failed" : L"Rename failed"); MessageBoxW(window_, (source.native() + L"\n\n" + error).c_str(), moving ? L"Poppy — Move" : L"Poppy — Rename", MB_OK | MB_ICONWARNING); return; }
            for (const auto& item : buffers) if (!item.version.empty() && item.buffer->baseline == item.baseline) item.buffer->fileVersion = item.version;
            recordExplorer({source, destination, ExplorerEditKind::Move});
            applyRelocation(source, destination);
            status((moving ? L"Moved to " : L"Renamed to ") + (moving ? destination.native() : destination.filename().native()));
            if (owner_ && owner_->changed) owner_->changed();
        });
    });
}
void ProjectRuntime::Impl::applyRelocation(const ResourceId& source, const ResourceId& destination, bool refreshView) {
    TreeItem item = 0, parent = 0;
    for (const auto& pair : nodes_) if (const auto n = node(pair.second)) {
        if (pathKey(n->path) == pathKey(source)) item = pair.second;
        if (pathKey(n->path) == pathKey(destination.parent_path())) parent = pair.second;
    }
    const bool moving = pathKey(source.parent_path()) != pathKey(destination.parent_path());
    saveTab(); ++generation_; for (auto& serial : serial_) ++serial;
    for (auto& view : viewers_) view.cancelFileWindowRequest();
    std::map<std::wstring, ResourceId> expanded;
    for (const auto& pair : expandedPaths_) { auto path = relocateResource(pair.second, source, destination); expanded[pathKey(path)] = std::move(path); }
    expandedPaths_ = std::move(expanded); pendingTreeSelection_ = destination;
    pendingExplorerFile_ = relocateResource(pendingExplorerFile_, source, destination);
    for (auto path = destination.parent_path(); root_.contains(path); path = path.parent_path()) {
        expandedPaths_[pathKey(path)] = path;
        if (path == root_ || path == path.parent_path()) break;
    }
    {
        Tree::Batch batch(explorer_);
        if (moving && item) {
            if (parent) explorer_.reparent(item, parent);
            else explorer_.erase(item);
        }
        for (const auto& pair : nodes_) if (auto current = node(pair.second)) {
            current->path = relocateResource(current->path, source, destination); current->loading = false; updateLabel(pair.second);
        }
        for (const auto& pair : nodes_) if (const auto current = node(pair.second); current && current->directory) explorer_.sort(pair.second, explorerLess);
        if (refreshView && moving && node(parent)) requestDirectory(parent);
    }
    for (auto& tab : tabs_) {
        tab.comparePath = relocateResource(tab.comparePath, source, destination);
        const auto gitRoot = relocateResource(tab.gitRoot, source, destination);
        const bool repositoryMoved = pathKey(gitRoot) != pathKey(tab.gitRoot);
        tab.gitRoot = gitRoot;
        if ((tab.diffKind == GitDiffKind::Commit || tab.diffKind == GitDiffKind::Compare) && !repositoryMoved) continue;
        const auto path = relocateResource(tab.path, source, destination);
        if (path == tab.path) continue;
        tab.path = path;
        if (tab.buffer) { tab.buffer->document.language = path.filename() == L"CMakeLists.txt" ? Language::Config : languageFor(utf8(path.extension().native())); indexDocument(tab.buffer->document); }
    }
    for (const auto& weak : navigationTabs_) if (const auto entry = weak.lock()) {
        auto& tab = entry->tab;
        tab.comparePath = relocateResource(tab.comparePath, source, destination);
        const auto gitRoot = relocateResource(tab.gitRoot, source, destination);
        const bool repositoryMoved = pathKey(gitRoot) != pathKey(tab.gitRoot);
        tab.gitRoot = gitRoot;
        if ((tab.diffKind != GitDiffKind::Commit && tab.diffKind != GitDiffKind::Compare) || repositoryMoved) tab.path = relocateResource(tab.path, source, destination);
    }
    terminal_.relocate(source, destination);
    if (refreshView) { layout(); refresh(); }
}
void ProjectRuntime::Impl::discardBackups(std::vector<ResourceId> paths) {
    if (paths.empty()) return;
    const auto provider = provider_;
    worker_->submit(L"undo-cleanup:" + wide(newSessionId()), [this, provider, paths = std::move(paths)] {
        for (const auto& path : paths) {
            const auto error = provider->removeResource(path);
            if (!error.empty()) worker_->complete([this, path, error] { status(L"Cannot remove Undo backup " + path.native() + L": " + error); });
        }
    });
}
void ProjectRuntime::Impl::recordExplorer(ExplorerEdit edit) {
    discardBackups(explorerHistory_.record(std::move(edit)));
}
void ProjectRuntime::Impl::stopExplorerHistory(ShutdownProgress* progress) {
    if (historyStopped_ || !worker_) return;
    historyStopped_ = true;
    if (progress) progress->wait([this] { worker_->drain(); }); else worker_->drain();
    worker_->dispatch();
    discardBackups(explorerHistory_.clear());
    if (progress) progress->wait([this] { worker_->drain(); }); else worker_->drain();
    worker_->dispatch();
}
void ProjectRuntime::Impl::recordCreation(const ResourceId& path, const ResourceId& selection) {
    const auto backup = root_.parent_path() / (L".poppy-undo-" + wide(newSessionId()));
    recordExplorer({backup, path, ExplorerEditKind::Create, selection.empty() ? path : selection});
}
bool ProjectRuntime::Impl::canReplayExplorer(bool redo) const {
    return !renamePending_ && !pastePending_ && !createPending_ && !gitStagePending_ && !gitDiscardPending_ && !gitStashPending_ && !gitCommitPending_ &&
        (!root_.wsl() || (connected_ && provider_->state() == ConnectionState::Ready)) && explorerHistory_.next(redo);
}
void ProjectRuntime::Impl::replayExplorer(bool redo) {
    if (!canReplayExplorer(redo)) return;
    saveTab(); endTabDrag();
    auto pending = explorerHistory_.nextBatch(redo);
    for (auto& edit : *pending) if (edit.kind != ExplorerEditKind::Move && !edit.restores(redo)) {
        edit.expanded.clear();
        for (const auto& pair : expandedPaths_) if (edit.resource().contains(pair.second)) edit.expanded.push_back(pair.second);
        if (const auto selected = node(explorer_.selection()); selected && edit.resource().contains(selected->path)) edit.selection = selected->path;
    }
    struct BufferVersion { ResourceId path; std::shared_ptr<EditBuffer> buffer; std::string baseline, version; };
    std::vector<BufferVersion> buffers;
    if (root_.wsl()) for (const auto& edit : *pending) for (const auto& tab : tabs_) if (tab.buffer) {
        const auto source = redo ? edit.before : edit.after, destination = redo ? edit.after : edit.before;
        if (edit.kind == ExplorerEditKind::Move && source.contains(tab.path)) buffers.push_back({relocateResource(tab.path, source, destination), tab.buffer, tab.buffer->baseline, {}});
        else if (edit.kind != ExplorerEditKind::Move && edit.restores(redo) && destination.contains(tab.path)) buffers.push_back({tab.path, tab.buffer, tab.buffer->baseline, {}});
    }
    renamePending_ = true; status(redo ? L"Redoing Explorer operation…" : L"Undoing Explorer operation…");
    worker_->submit(L"explorer-history", [this, redo, buffers = std::move(buffers)]() mutable {
        std::vector<ExplorerEdit> applied;
        const auto error = explorerHistory_.replay(redo, [this](const ResourceId& from, const ResourceId& to) { return provider_->renameResource(from, to); }, &applied);
        for (auto& buffer : buffers) if (std::any_of(applied.begin(), applied.end(), [&](const ExplorerEdit& edit) {
            return (edit.kind == ExplorerEditKind::Move || edit.restores(redo)) && (redo ? edit.after : edit.before).contains(buffer.path);
        })) {
            try { const auto file = provider_->readFile(buffer.path); if (file.error.empty() && file.bytes == buffer.baseline) buffer.version = file.version; }
            catch (const std::exception&) { /* Keep successful filesystem operations when a version read fails. */ }
        }
        worker_->complete([this, redo, applied = std::move(applied), error, buffers = std::move(buffers)] {
            renamePending_ = false;
            for (const auto& buffer : buffers) if (!buffer.version.empty() && buffer.buffer->baseline == buffer.baseline) buffer.buffer->fileVersion = buffer.version;
            if (!applied.empty()) {
                applyExplorerBatch(applied, redo);
                if (owner_ && owner_->changed) owner_->changed();
            }
            if (!error.empty()) {
                status(L"Explorer Undo/Redo failed");
                MessageBoxW(window_, error.c_str(), L"Poppy — Explorer Undo/Redo", MB_OK | MB_ICONWARNING); return;
            }
            status(redo ? L"Explorer operation redone" : L"Explorer operation undone");
        });
    });
}
TreeItem ProjectRuntime::Impl::insert(TreeItem parent, const Entry& entry) {
    if (nodes_.size() >= maxTreeNodes) return 0;
    auto n = std::make_unique<Node>(); n->path = entry.path; n->id = nextId_++; n->directory = entry.directory; n->reparse = entry.reparse; n->unsupported = entry.unsupported; n->label = entry.label;
    const auto item = explorer_.insert(parent, L"", n->directory && !n->reparse, reinterpret_cast<uintptr_t>(n.get()));
    if (item) { nodes_[n->id] = item; n.release(); updateLabel(item); }
    return item;
}
void ProjectRuntime::Impl::openFolder(ResourceId path) {
    restoringProject_ = true;
    quickOpen_.close(); comparePicker_.close();
    endTabDrag();
    root_ = std::move(path); provider_ = createProjectProvider(root_); connected_ = !root_.wsl();
    terminal_.setProvider(provider_); quickOpen_.setProvider(provider_);
    searchPane_.setContext(root_, provider_);
    auto saved = std::move(initialState_);
    restoreProject(saved.value_or(ProjectSession{}));
    if (!saved) expandedPaths_[pathKey(root_)] = root_;
    viewer().message(L"Select a file on the left.\n\nEdit here and save with Ctrl+S, or use your AI CLI in the terminal.");
    updateGitFiles();
    rootItem_ = insert(0, {root_, true, false, false, {}});
    if (expandedPaths_.count(pathKey(root_))) requestDirectory(rootItem_);
    if (pathKey(pendingTreeSelection_) == pathKey(root_)) { explorer_.select(rootItem_, false); pendingTreeSelection_.clear(); }
    terminal_.setDirectory(root_); watch(); if (connected_) quickOpen_.setRoot(root_); refreshGit();
    SetWindowTextW(window_, (L"Poppy — " + root_.native()).c_str()); status(L"F5: refresh  ·  F6: diff  ·  Ctrl+J: terminal"); InvalidateRect(window_, nullptr, FALSE);
    if (root_.wsl() && active_) connectRemote();
    normalizeGroups(); layout(false); loadGroups();
    restoringProject_ = false;
}
void ProjectRuntime::Impl::connectRemote() {
    if (connecting_ || !provider_ || !root_.wsl()) return;
    connecting_ = true; connected_ = false; connectionError_.clear();
    status(L"Connecting to WSL · " + wide(root_.location().distro) + L"…");
    if (owner_ && owner_->changed) owner_->changed();
    const auto root = root_; const auto generation = ++generation_;
    for (auto& view : viewers_) view.cancelFileWindowRequest();
    worker_->submit(L"connect-wsl", [this, root, generation, expectedUid = wslUid_] {
        ResourceId resolved; std::wstring error;
        try { provider_->reconnect(); provider_->expectIdentity(expectedUid); resolved = provider_->connect(root); }
        catch (const std::exception& failure) { error = wide(failure.what()); }
        worker_->complete([this, resolved, generation, error] {
            if (generation_ != generation) return;
            connecting_ = false; connectionError_ = error;
            if (!error.empty()) { status(L"WSL unavailable. " + error + L"  ·  F5: reconnect"); if (!viewer().hasDocument()) viewer().message(error + L"\n\nPress F5 to reconnect."); }
            else {
                const auto previous = root_; root_ = resolved; connected_ = true; wslUid_ = provider_->identity(); git_.reset(); watchLimited_ = false;
                std::map<std::wstring, ResourceId> expanded;
                for (const auto& item : expandedPaths_) { auto path = relocateResource(item.second, previous, root_); expanded[pathKey(path)] = std::move(path); }
                expandedPaths_ = std::move(expanded); expandedPaths_[pathKey(root_)] = root_;
                pendingTreeSelection_ = relocateResource(pendingTreeSelection_, previous, root_);
                pendingExplorerFile_ = relocateResource(pendingExplorerFile_, previous, root_);
                gitRepository_ = relocateResource(gitRepository_, previous, root_);
                contextOwner_ = relocateResource(contextOwner_, previous, root_);
                for (auto& owner : contextOwners_) owner = relocateResource(owner, previous, root_);
                for (auto& tab : tabs_) { tab.path = relocateResource(tab.path, previous, root_); tab.gitRoot = relocateResource(tab.gitRoot, previous, root_); tab.comparePath = relocateResource(tab.comparePath, previous, root_); }
                for (const auto& weak : navigationTabs_) if (const auto entry = weak.lock()) {
                    entry->tab.path = relocateResource(entry->tab.path, previous, root_);
                    entry->tab.gitRoot = relocateResource(entry->tab.gitRoot, previous, root_);
                    entry->tab.comparePath = relocateResource(entry->tab.comparePath, previous, root_);
                }
                for (const auto& pair : nodes_) if (auto n = node(pair.second)) { n->path = relocateResource(n->path, previous, root_); n->loading = false; updateLabel(pair.second); }
                terminal_.relocate(previous, root_); terminal_.setDirectory(root_); quickOpen_.setRoot(root_); searchPane_.setContext(root_, provider_);
                fileDirty_ = true; requestDirectory(rootItem_); refresh(false); status(L"WSL connected · " + wide(root_.location().distro));
                if (owner_ && owner_->resolved) owner_->resolved(root_);
            }
            layout(false); if (owner_ && owner_->changed) owner_->changed();
        });
    });
}
ProjectSession ProjectRuntime::Impl::saveSession() {
    saveTab();
    ProjectSession state;
    normalizeGroups(); state.dockLayout = dock_.save();
    state.wslUid = wslUid_;
    state.sidebar = sidebar_; state.terminalHeight = terminalHeight_; state.terminalVisible = terminalVisible_;
    state.gitSidebar = activeSidebar_ == Sidebar::Git; state.contextSidebar = activeSidebar_ == Sidebar::Context;
    state.searchSidebar = activeSidebar_ == Sidebar::Search; state.search = searchPane_.snapshot();
    state.diffInline = viewer().diffInline(); state.gitTree = gitTreeView_; state.firstTabRow = editorGroups_[0].firstRow; state.rightTabRow = editorGroups_[1].firstRow; state.editorRatio = editorRatio_;
    saveEditorTabs(state, tabs_, activeTab_);
    for (const auto& entry : expandedPaths_) state.expanded.push_back(entry.second.u8string());
    if (!pendingExplorerFile_.empty()) state.selected = pendingExplorerFile_.u8string();
    else if (!pendingTreeSelection_.empty()) state.selected = pendingTreeSelection_.u8string();
    else if (const auto selected = node(explorer_.selection())) state.selected = selected->path.u8string();
    // While CONTEXT is shown, the tree's scroll belongs to .context.
    state.explorerTop = !restoredScroll_ ? restoreExplorerTop_ : contextTree_ ? explorerView_.top : explorer_.top();
    state.explorerLeft = !restoredScroll_ ? restoreExplorerLeft_ : contextTree_ ? explorerView_.left : explorer_.left();
    state.gitTop = git_ ? changes_.top() : restoreGitTop_; state.gitLeft = git_ ? changes_.left() : restoreGitLeft_;
    if (const auto selected = sourceNode(changes_.selection())) state.gitSelected = utf8(selected->path);
    else state.gitSelected = pendingGitSelection_;
    for (const auto& path : collapsedGitPaths_) state.collapsedGit.push_back(utf8(path));
    const auto focus = GetFocus();
    if (focus && focus == terminal_.window()) focusedPane_ = "terminal";
    else if (focus == tree_) focusedPane_ = "explorer";
    else if (focus == gitTree_) focusedPane_ = "git";
    else if (focus == viewer().window() || IsChild(viewer().window(), focus)) focusedPane_ = "viewer";
    state.focusedPane = focusedPane_;
    terminal_.snapshot(state);
    return state;
}
void ProjectRuntime::Impl::restoreProject(const ProjectSession& original) {
    ProjectSession state = original;
    RECT rect{}; GetClientRect(window_, &rect);
    if (rect.bottom <= 0) {
        GetClientRect(GetParent(window_), &rect);
        RECT status{}; GetWindowRect(statusBar_.window(), &status);
        rect.bottom = std::max(0L, rect.bottom - (status.bottom - status.top));
    }
    dock_ = restoreDockLayout(state, MulDiv(rect.bottom, 96, dpi_));
    for (const auto& node : dock_.nodes()) if (node.leaf()) ensureGroup(node.group);
    wslUid_ = state.wslUid;
    focusedPane_ = state.focusedPane == "branch" ? "git" : state.focusedPane;
    editorGroups_[0].firstRow = state.firstTabRow; editorGroups_[1].firstRow = state.rightTabRow; editorRatio_ = state.editorRatio;
    restoreExplorerTop_ = state.explorerTop; restoreExplorerLeft_ = state.explorerLeft;
    restoreGitTop_ = state.gitTop; restoreGitLeft_ = state.gitLeft; pendingGitSelection_ = state.gitSelected;
    for (const auto& path : state.collapsedGit) collapsedGitPaths_.insert(wide(path));
    terminal_.setDirectory(root_); terminal_.restore(state);
    for (auto& view : viewers_) view.setDiffLayout(state.diffInline);
    gitTreeView_ = state.gitTree;
    sidebar_ = state.sidebar; terminalHeight_ = state.terminalHeight; terminalVisible_ = state.terminalVisible;
    activeSidebar_ = state.searchSidebar ? Sidebar::Search : state.contextSidebar ? Sidebar::Context : (state.branchSidebar || state.gitSidebar) ? Sidebar::Git : Sidebar::Explorer;
    searchPane_.restore(state.search);
    searchActivity_.select(activeSidebar_ == Sidebar::Search); searchPane_.active(active_ && activeSidebar_ == Sidebar::Search);
    selectActivities();
    for (const auto& path : state.expanded) {
        auto directory = root_.at(path).lexically_normal().make_preferred();
        const auto key = pathKey(directory);
        if (root_.contains(directory)) expandedPaths_[key] = std::move(directory);
    }
    pendingTreeSelection_ = root_.at(state.selected);
    for (size_t i = 0; i < state.tabs.size(); ++i) {
        const auto& saved = state.tabs[i];
        const auto path = restoreEditorTabPath(saved.path, root_);
        if (!path.is_absolute()) continue;
        Tab target{path, saved.diff, saved.fileView, saved.diffView, saved.pinned, {}, saved.group, saved.displayed, saved.diffKind, saved.revision, saved.allChanges, {}, {}, false, saved.gitRoot.empty() ? ResourceId{} : root_.at(saved.gitRoot), {}, false, {}, {}};
        if (!saved.comparePath.empty()) { target.comparePath = restoreEditorTabPath(saved.comparePath, root_); target.diff = true; }
        const auto duplicate = std::find_if(tabs_.begin(), tabs_.end(), [&](const Tab& tab) { return tabKey(tab) == tabKey(target); });
        if (duplicate != tabs_.end()) continue;
        if (i <= state.activeTab) activeTab_ = tabs_.size();
        tabs_.push_back(std::move(target));
    }
    syncTerminalTabs();
    // Restore interleaved editor/terminal ordering and the selected tab per leaf.
    std::map<std::string, size_t> order;
    for (const auto& node : dock_.nodes()) if (node.leaf()) for (const auto& key : node.tabs) order.emplace(key, order.size());
    const auto activeEditor = activeTab_ < tabs_.size() ? tabKey(tabs_[activeTab_]) : std::wstring{};
    std::stable_sort(tabs_.begin(), tabs_.end(), [&](const Tab& a, const Tab& b) {
        const auto left = order.find(utf8(tabKey(a))), right = order.find(utf8(tabKey(b)));
        return (left == order.end() ? order.size() : left->second) < (right == order.end() ? order.size() : right->second);
    });
    for (const auto& node : dock_.nodes()) if (node.leaf() && !node.active.empty()) {
        const auto selected = std::find_if(tabs_.begin(), tabs_.end(), [&](const Tab& tab) { return tab.group == node.group && utf8(tabKey(tab)) == node.active; });
        if (selected != tabs_.end()) {
            for (auto& tab : tabs_) if (tab.group == node.group) tab.displayed = false;
            selected->displayed = true;
        }
    }
    const auto active = std::find_if(tabs_.begin(), tabs_.end(), [&](const Tab& tab) {
        return focusedPane_ == "terminal" ? tab.terminalId == state.activeTerminal : tabKey(tab) == activeEditor;
    });
    if (active != tabs_.end()) focusedGroup_ = active->group;

}
void ProjectRuntime::Impl::forgetExpanded(const ResourceId& path) {
    for (auto iterator = expandedPaths_.begin(); iterator != expandedPaths_.end();) {
        if (path.contains(iterator->second)) iterator = expandedPaths_.erase(iterator);
        else ++iterator;
    }
}
void ProjectRuntime::Impl::requestDirectory(TreeItem item, bool expand) {
    const auto n = node(item); if (!n || !n->directory || n->reparse || (root_.wsl() && !connected_)) return;
    if (expand) {
        n->expandRequested = true;
        expandedPaths_[pathKey(n->path)] = n->path;
    } else n->preload = true;
    if (n->loading) return;
    n->loading = true; const auto path = n->path; const auto id = n->id, generation = generation_;
    worker_->submit(L"dir:" + std::to_wstring(id), [this, path, id, generation] {
        auto result = std::make_shared<DirectoryResult>();
        static_cast<ProviderListing&>(*result) = provider_->listDirectory(path);
        if (result->error.empty()) {
            std::vector<std::string> names;
            for (const auto& entry : result->entries) if (!entry.unsupported) names.push_back(entry.path.filename().u8string());
            result->ignored = ignoredNames(*provider_, path, names, worker_->cancellation());
        }
        worker_->complete([this, result, id, generation] {
            if (generation != generation_) return;
            const auto found = nodes_.find(id); if (found == nodes_.end()) return;
            auto n = node(found->second); if (!n) return; n->loading = false;
            const bool preload = std::exchange(n->preload, false);
            if (!n->expandRequested && !preload) { n->loaded = false; return; }
            n->loaded = result->error.empty(); n->loadFailed = !n->loaded;
            applyDirectory(found->second, n, *result);
            if (n->loaded && n->expandRequested) explorer_.expand(found->second, true);
            // Any listing can be on the way to the selected .context.
            if (activeSidebar_ == Sidebar::Context) {
                if (syncContextTree()) layout(false);
                InvalidateRect(window_, &sidebarRect_, FALSE);
            }
            if (!restoredScroll_ && std::none_of(nodes_.begin(), nodes_.end(), [this](const auto& pair) { const auto value = node(pair.second); return value && value->loading; })) {
                if (contextTree_) { explorerView_.top = restoreExplorerTop_; explorerView_.left = restoreExplorerLeft_; }
                else explorer_.restoreScroll(restoreExplorerTop_, restoreExplorerLeft_);
                restoredScroll_ = true;
            }
            if (result->error.empty()) revealPendingFile();
            else if (n->path.contains(pendingExplorerFile_)) pendingExplorerFile_.clear();
        });
    });
}
void ProjectRuntime::Impl::applyDirectory(TreeItem item, Node* directory, const DirectoryResult& result) {
    statusDirty_ = true;
    if (!result.error.empty()) { status(L"Folder: " + result.error); return; }
    bool truncated = result.truncated;
    std::map<std::wstring, TreeItem> existing;
    for (auto child = explorer_.child(item); child; child = explorer_.next(child)) if (const auto n = node(child)) existing[n->unsupported ? L"unsupported:" + n->label : pathKey(n->path)] = child;
    Tree::Batch batch(explorer_);
    for (const auto& entry : result.entries) {
        const auto found = existing.find(entry.unsupported ? L"unsupported:" + entry.label : pathKey(entry.path));
        if (found != existing.end()) {
            auto n = node(found->second);
            if (n && n->directory == entry.directory && n->reparse == entry.reparse && n->unsupported == entry.unsupported) {
                n->ignored = !entry.unsupported && result.ignored.count(entry.path.filename().u8string());
                updateLabel(found->second); existing.erase(found); continue;
            }
            if (n) forgetExpanded(n->path);
            explorer_.erase(found->second); existing.erase(found);
        }
        const auto child = insert(item, entry);
        if (!child) truncated = true;
        else { node(child)->ignored = !entry.unsupported && result.ignored.count(entry.path.filename().u8string()); updateLabel(child); }
    }
    for (const auto& stale : existing) { if (const auto n = node(stale.second)) forgetExpanded(n->path); explorer_.erase(stale.second); }
    explorer_.sort(item, explorerLess);
    bool selectionAdded = false;
    for (auto child = explorer_.child(item); child; child = explorer_.next(child)) {
        const auto n = node(child); if (!n) continue;
        if (n->directory && !n->loaded && !n->loading && expandedPaths_.count(pathKey(n->path))) requestDirectory(child);
        if (pendingTreeSelections_.erase(pathKey(n->path))) { explorer_.addSelection(child); selectionAdded = true; }
        if (!pendingTreeSelection_.empty() && pathKey(n->path) == pathKey(pendingTreeSelection_)) {
            explorer_.select(child, false); pendingTreeSelection_.clear();
        }
    }
    if (selectionAdded) explorer_.showSelection();
    if (directory->truncated != truncated) { if (truncated) ++partialFolders_; else --partialFolders_; directory->truncated = truncated; }
    if (truncated || nodes_.size() >= maxTreeNodes) status(L"Explorer limit: 10,000 items/folder, 50,000 retained nodes.");
}
void ProjectRuntime::Impl::revealActiveFile() {
    pendingExplorerFile_.clear();
    if (activeTab_ >= tabs_.size() || !tabs_[activeTab_].terminalId.empty() || tabs_[activeTab_].allChanges) return;
    const auto& path = tabs_[activeTab_].path;
    if (path.empty() || !root_.contains(path) || pathKey(path) == pathKey(root_)) return;
    // CONTEXT cannot show files outside .context.
    if (contextTree_) { const auto folder = node(contextRoot_); if (!folder || !folder->path.contains(path)) return; }
    pendingTreeSelection_.clear(); pendingTreeSelections_.clear();
    pendingExplorerFile_ = path;
    revealPendingFile();
}
void ProjectRuntime::Impl::revealPendingFile() {
    if (pendingExplorerFile_.empty()) return;
    Tree::Batch batch(explorer_);
    auto item = rootItem_;
    while (const auto n = node(item)) {
        if (pathKey(n->path) == pathKey(pendingExplorerFile_)) {
            if (!n->directory && !n->unsupported) {
                explorer_.select(item, false);
                explorer_.showSelection(true);
            }
            pendingExplorerFile_.clear(); return;
        }
        if (!n->directory || n->reparse || n->unsupported || !n->path.contains(pendingExplorerFile_)) break;
        if (n->loading) return;
        // Walk only the target's ancestors; never enumerate on the UI thread.
        if (!n->loaded) { requestDirectory(item); return; }
        explorer_.expand(item, true);
        auto child = explorer_.child(item);
        for (; child; child = explorer_.next(child)) {
            const auto value = node(child);
            if (value && !value->unsupported && value->path.contains(pendingExplorerFile_)) break;
        }
        item = child;
    }
    // Missing files and paths beneath links have no selectable Explorer row.
    pendingExplorerFile_.clear();
}
void ProjectRuntime::Impl::normalizeGroups() {
    int firstGroup = 0;
    for (const auto& node : dock_.nodes()) if (node.leaf()) { firstGroup = node.group; break; }
    for (const auto& node : dock_.nodes()) if (node.leaf()) ensureGroup(node.group);
    for (auto& tab : tabs_) if (!dock_.pane(tab.group)) tab.group = firstGroup;
    for (int group = 0; group < groupCount(); ++group) {
        bool selected = false;
        for (auto& tab : tabs_) if (tab.group == group && tab.displayed) { if (selected) tab.displayed = false; selected = true; }
        if (!selected) {
            const auto found = std::find_if(tabs_.begin(), tabs_.end(), [group](const Tab& tab) { return tab.group == group; });
            if (found != tabs_.end()) found->displayed = true;
        }
        if (auto pane = dock_.pane(group)) {
            pane->tabs.clear(); pane->active.clear();
            for (const auto& tab : tabs_) if (tab.group == group) {
                const auto key = utf8(tabKey(tab)); pane->tabs.push_back(key);
                if (tab.displayed) pane->active = key;
            }
        }
    }
    if (!dock_.pane(focusedGroup_)) focusedGroup_ = firstGroup;
    activeTab_ = groupTab(focusedGroup_);
}
RECT ProjectRuntime::Impl::tabBounds(size_t index) const { return tabRects_[index]; }
bool ProjectRuntime::Impl::htmlTab(int group) const {
    const auto index = groupTab(group);
    return index < tabs_.size() && tabs_[index].terminalId.empty() && !tabs_[index].diff && tabs_[index].diffKind != GitDiffKind::Commit && isHtmlExtension(tabs_[index].path.extension().native());
}
bool ProjectRuntime::Impl::csvTab(int group) const {
    const auto index = groupTab(group);
    return index < tabs_.size() && tabs_[index].terminalId.empty() && !tabs_[index].diff && tabs_[index].diffKind != GitDiffKind::Commit && isCsvExtension(tabs_[index].path.extension().native());
}
bool ProjectRuntime::Impl::csvDiffTab(int group) const {
    const auto index = groupTab(group);
    return index < tabs_.size() && tabs_[index].terminalId.empty() && tabs_[index].diff && !tabs_[index].allChanges && isCsvExtension(tabs_[index].path.extension().native());
}
RECT ProjectRuntime::Impl::editorModeButton(int group, int mode) const {
    auto rect = editorGroups_[group].tools;
    const int count = editorModeCount(group), width = rect.right - rect.left;
    const auto left = rect.left;
    rect.left = left + width * mode / count; rect.right = left + width * (mode + 1) / count;
    return rect;
}
bool ProjectRuntime::Impl::selectEditorMode(POINT point) {
    for (int group = 0; group < groupCount(); ++group) for (int mode = 0; mode < editorModeCount(group); ++mode) {
        const auto button = editorModeButton(group, mode);
        if (!PtInRect(&button, point)) continue;
        const bool second = mode == 1;
        if (htmlTab(group)) viewers_[group].setHtmlPreview(second);
        else if (csvTab(group)) viewers_[group].setCsvTable(second);
        else if (mode == 2) viewers_[group].setCsvDiffTable(true);
        else { viewers_[group].setCsvDiffTable(false); viewers_[group].setDiffLayout(second); }
        SetFocus(viewers_[group].window());
        return true;
    }
    return false;
}
int ProjectRuntime::Impl::diffControlsWidth(int group, std::vector<std::pair<DiffControl, int>>& controls) const {
    const auto selected = groupTab(group);
    if (selected >= tabs_.size() || !tabs_[selected].diff) return 0;
    const auto scaled = [this](int value) { return MulDiv(value, dpi_, 96); };
    const auto text = [this](const wchar_t* label) { return renderer_.textWidth(label); };
    // Checkboxes: box, gap and label. Buttons keep the width of their longest label.
    const int checkbox = scaled(22 + 6 + 10);
    if (tabs_[selected].allChanges) {
        controls.push_back({DiffControl::OneFile, checkbox + text(L"1ファイルずつ表示")});
        if (diffOptions_.oneFile) {
            controls.push_back({DiffControl::PreviousFile, scaled(20)});
            controls.push_back({DiffControl::FileNumber, text(L"000 / 000") + scaled(8)});
            controls.push_back({DiffControl::NextFile, scaled(20)});
        }
    }
    controls.push_back({DiffControl::FullFile, checkbox + text(L"Show full file")});
    controls.push_back({DiffControl::Context, std::max(text(L"More Context"), text(L"Less Context")) + scaled(28)});
    int side = 0;
    for (const auto value : {DiffSide::Both, DiffSide::Before, DiffSide::After}) side = std::max(side, text(diffSideLabel(value)));
    controls.push_back({DiffControl::Side, side + scaled(44)});
    int width = scaled(6);
    for (const auto& control : controls) width += control.second;
    return width;
}
void ProjectRuntime::Impl::revealDiffFile(int group) {
    const auto index = groupTab(group);
    const auto file = viewers_[group].shownDiffFile();
    if (!git_ || index >= tabs_.size() || !tabs_[index].allChanges || file.empty()) return;
    const auto& tab = tabs_[index];
    const auto repo = git_->repository(tab.gitRoot.empty() ? tab.path : tab.gitRoot);
    if (!repo || !repo->error.empty()) return;
    const auto root = tab.gitRoot.empty() ? repo->root : tab.gitRoot;
    const auto relative = wide(file);
    if (!sidebarVisible_ || activeSidebar_ != Sidebar::Git) {
        sidebarVisible_ = true; activeSidebar_ = Sidebar::Git; layout(false);
        selectActivities(); searchPane_.active(false);
        if (owner_ && owner_->changed) owner_->changed();
        refreshGit();
    }
    // Working changes are Source rows; files of a commit or comparison are File rows.
    const auto matches = [&](TreeItem item) {
        const auto n = historyNode(item);
        if (!n) return false;
        if (n->kind == HistoryKind::Source) {
            const auto& source = n->source;
            if (source.directory || source.group || source.entry == noGitChange || source.repository >= git_->repositories.size()) return false;
            if (tab.diffKind != (source.staged ? GitDiffKind::Staged : GitDiffKind::Changes)) return false;
            const auto& owner = *git_->repositories[source.repository];
            return pathKey(owner.root) == pathKey(root) && source.entry < owner.entries.size() &&
                owner.entries[source.entry].path.lexically_relative(owner.root).generic_wstring() == relative;
        }
        return n->kind == HistoryKind::File && n->diffKind == tab.diffKind && n->revision == tab.revision &&
            pathKey(n->root) == pathKey(root) && n->path.lexically_relative(n->root).generic_wstring() == relative;
    };
    TreeItem found = 0;
    std::vector<TreeItem> pending;
    for (auto item = changes_.child(); item; item = changes_.next(item)) pending.push_back(item);
    while (!pending.empty() && !found) {
        const auto item = pending.back(); pending.pop_back();
        if (matches(item)) { found = item; break; }
        for (auto child = changes_.child(item); child; child = changes_.next(child)) pending.push_back(child);
    }
    if (!found) {
        // Rows still loading select the file when they arrive.
        if (tab.diffKind == GitDiffKind::Changes || tab.diffKind == GitDiffKind::Staged)
            pendingGitSelection_ = utf8((git_->repositories.size() > 1 ? L"repository:" + pathKey(root) + L"\n" : std::wstring{}) +
                (tab.diffKind == GitDiffKind::Staged ? L"staged:" : L"changes:") + relative);
        return;
    }
    // A file inside a collapsed row selects the nearest row that shows.
    auto selection = found;
    for (auto item = found; item;) {
        const auto node = changes_.item(item); item = node ? node->parent : 0;
        if (const auto parent = changes_.item(item); parent && !parent->expanded) selection = item;
    }
    changes_.select(selection, false);
    InvalidateRect(gitTree_, nullptr, FALSE);
}
void ProjectRuntime::Impl::setDiffOptions(const DiffViewOptions& options) {
    diffOptions_ = options;
    for (auto& view : viewers_) view.setDiffOptions(options);
    // The file controls come and go with one file at a time.
    layout(false); InvalidateRect(window_, nullptr, FALSE);
}
bool ProjectRuntime::Impl::selectDiffControl(POINT point) {
    for (int group = 0; group < groupCount(); ++group) for (const auto& [control, rect] : editorGroups_[group].diffControls) {
        if (!PtInRect(&rect, point)) continue;
        auto& view = viewers_[group];
        if (view.csvDiffTable()) return true;
        auto options = diffOptions_;
        const auto shown = groupTab(group);
        const bool files = shown < tabs_.size() && tabs_[shown].allChanges;
        switch (control) {
        case DiffControl::OneFile: options.oneFile = !options.oneFile; setDiffOptions(options); break;
        case DiffControl::FullFile: options.setFull(files, !options.full(files)); setDiffOptions(options); break;
        case DiffControl::Context: if (!options.full(files)) { options.moreContext = !options.moreContext; setDiffOptions(options); } break;
        case DiffControl::PreviousFile: if (view.diffFileIndex()) view.showDiffFile(view.diffFileIndex() - 1); break;
        case DiffControl::NextFile: view.showDiffFile(view.diffFileIndex() + 1); break;
        case DiffControl::FileNumber: break;
        case DiffControl::Side: {
            HMENU menu = CreatePopupMenu(); if (!menu) break;
            for (const auto side : {DiffSide::Both, DiffSide::Before, DiffSide::After})
                AppendMenuW(menu, MF_STRING | (side == options.side ? MF_CHECKED : 0), diffSideCommand + static_cast<UINT>(side), diffSideLabel(side));
            POINT screen{rect.left, rect.bottom}; ClientToScreen(window_, &screen);
            const UINT command = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_LEFTALIGN | TPM_TOPALIGN, screen.x, screen.y, 0, window_, nullptr);
            DestroyMenu(menu);
            if (command >= diffSideCommand && command <= diffSideCommand + static_cast<UINT>(DiffSide::After)) {
                options.side = static_cast<DiffSide>(command - diffSideCommand); setDiffOptions(options);
            }
            break;
        }
        }
        InvalidateRect(window_, nullptr, FALSE);
        SetFocus(view.window());
        return true;
    }
    return false;
}
bool ProjectRuntime::Impl::tabVisible(size_t i) const {
    const auto& pane = editorGroups_[tabs_[i].group]; const auto rect = tabBounds(i);
    return rect.top >= pane.tabs.top && rect.bottom <= pane.tabs.bottom && rect.right > rect.left && pane.tabs.bottom > pane.tabs.top;
}
size_t ProjectRuntime::Impl::tabAt(POINT point) const {
    for (const auto i : visibleTabs_) { const auto rect = tabBounds(i); if (PtInRect(&rect, point)) return i; }
    return tabs_.size();
}
std::optional<TabDrop> ProjectRuntime::Impl::tabDropAt(POINT point) const {
    if (!tabDrag_ || tabDrag_->index >= tabs_.size() || !PtInRect(&editorRect_, point)) return std::nullopt;
    const auto& source = tabs_[tabDrag_->index];
    for (const auto& placement : dockGeometry_.panes) {
        const int group = placement.group;
        const auto& pane = editorGroups_[group];
        if (PtInRect(&pane.tabs, point)) {
            const auto right = pane.tabRight(point.y);
            if (point.x >= right) return std::nullopt;
            const int stroke = std::max(2, MulDiv(3, dpi_, 96)), inset = MulDiv(3, dpi_, 96);
            const auto target = [&](size_t position, const RECT& rect, LONG x) {
                const LONG left = std::clamp<LONG>(x - stroke / 2, pane.tabs.left, std::max<LONG>(pane.tabs.left, right - stroke));
                return TabDrop{position, {left, rect.top + inset, left + stroke, rect.bottom - inset}, group, DockSide::Center, true};
            };
            std::optional<TabDrop> result;
            for (const auto i : pane.indices) {
                const auto rect = tabBounds(i);
                if (!tabVisible(i) || point.y < rect.top || point.y >= rect.bottom || tabs_[i].pinned != source.pinned) continue;
                if (point.x < rect.left + (rect.right - rect.left) / 2) return target(i, rect, rect.left);
                result = target(i + 1, rect, rect.right);
            }
            if (result) return result;
            size_t position = tabs_.size();
            for (const auto i : pane.indices) {
                if (source.pinned && !tabs_[i].pinned) { position = i; break; }
                position = i + 1;
            }
            return target(position, pane.tabs, pane.tabs.left);
        }
        if (!PtInRect(&pane.body, point)) continue;
        const DockRect body{pane.body.left, pane.body.top, pane.body.right, pane.body.bottom};
        auto side = DockLayout::dropSide(body, point.x, point.y);
        if (group == source.group && pane.indices.size() <= 1) side = DockSide::Center;
        const auto preview = DockLayout::preview(body, side);
        return TabDrop{tabs_.size(), {preview.left, preview.top, preview.right, preview.bottom}, group, side};
    }
    return std::nullopt;
}
void ProjectRuntime::Impl::updateTabDrag(POINT point) {
    if (!tabDrag_) return;
    auto& drag = *tabDrag_; drag.point = point;
    if (!drag.active) {
        if (std::abs(point.x - drag.origin.x) < GetSystemMetricsForDpi(SM_CXDRAG, dpi_) && std::abs(point.y - drag.origin.y) < GetSystemMetricsForDpi(SM_CYDRAG, dpi_)) return;
        drag.active = true; SendMessageW(tooltips_, TTM_ACTIVATE, FALSE, 0); SetTimer(window_, tabDragTimerId, 300, nullptr);
    }
    drag.target = tabDropAt(point);
    if (drag.target) {
        const auto rect = drag.target->marker;
        dropPreview_.show(rect);
    } else dropPreview_.hide();
    // Keep the grabbed point under the cursor, even at the client edges or
    // when scrolling the source tab strip changes its current bounds.
    auto rect = drag.source;
    OffsetRect(&rect, point.x - drag.origin.x, point.y - drag.origin.y);
    const auto& tab = tabs_[drag.index];
    auto title = titleFor(tab);
    if (tab.buffer && tab.buffer->dirty()) title += L" *";
    tabPreview_.show(rect, title, tab.preview);
}
void ProjectRuntime::Impl::scrollTabDrag() {
    if (!tabDrag_ || !tabDrag_->active) return;
    for (auto& pane : editorGroups_) {
        const auto point = tabDrag_->point;
        if (!pane.overflow() || !PtInRect(&pane.paging, point)) continue;
        const auto next = pane.pageButton(true);
        if (PtInRect(&next, point) && pane.firstRow + pane.rows < pane.starts.size()) ++pane.firstRow;
        else if (point.x < next.left && pane.firstRow) --pane.firstRow;
        else return;
        layout(false); return;
    }
}
void ProjectRuntime::Impl::endTabDrag(bool drop) {
    if (!tabDrag_) return;
    const auto drag = *tabDrag_; tabDrag_.reset(); KillTimer(window_, tabDragTimerId); dropPreview_.hide(); tabPreview_.hide();
    if (GetCapture() == window_) ReleaseCapture();
    if (!drag.active) return;
    SendMessageW(tooltips_, TTM_ACTIVATE, TRUE, 0);
    if (drop && drag.target) {
        // Returning to the same pane's body keeps tab order and layout intact.
        if (!drag.target->inStrip && drag.target->side == DockSide::Center && drag.target->group == tabs_[drag.index].group) { layout(); return; }
        saveTab(); const auto from = drag.index; auto tab = std::move(tabs_[from]);
        int targetGroup = drag.target->group;
        if (drag.target->side != DockSide::Center) {
            targetGroup = dock_.split(targetGroup, drag.target->side);
            if (targetGroup < 0) { tabs_[from] = std::move(tab); layout(); return; }
            ensureGroup(targetGroup);
        }
        tab.group = targetGroup; tab.displayed = true;
        for (auto& value : tabs_) if (value.group == targetGroup) value.displayed = false;
        tabs_.erase(tabs_.begin() + static_cast<std::ptrdiff_t>(from));
        size_t position = drag.target->position; if (position > from) --position;
        position = std::min(position, tabs_.size());
        if (!drag.target->inStrip) {
            position = tabs_.size();
            for (size_t i = 0; i < tabs_.size(); ++i) if (tabs_[i].group == targetGroup) {
                if (tab.pinned && !tabs_[i].pinned) { position = i; break; }
                position = i + 1;
            }
        }
        tabs_.insert(tabs_.begin() + static_cast<std::ptrdiff_t>(position), std::move(tab));
        // Moving a preview to another group replaces that group's clean preview.
        if (tabs_[position].preview) for (size_t i = tabs_.size(); i-- > 0;) {
            if (i != position && tabs_[i].group == targetGroup && tabs_[i].preview) {
                tabs_.erase(tabs_.begin() + static_cast<std::ptrdiff_t>(i));
                if (i < position) --position;
            }
        }
        focusedGroup_ = targetGroup; for (auto& serial : serial_) ++serial;
        pruneGroups(); normalizeGroups(); layout(); loadGroups(); SetFocus(selectedWindow());
        if (owner_ && owner_->changed) owner_->changed();
        return;
    }
    layout();
}
void ProjectRuntime::Impl::updateTabs(bool reveal) {
    statusDirty_ = true;
    if (reveal) { layout(true); return; }
    for (size_t i = 0; i < tabTools_; ++i) { TOOLINFOW tip{}; tip.cbSize = sizeof(tip); tip.hwnd = window_; tip.uId = 100 + i; SendMessageW(tooltips_, TTM_DELTOOLW, 0, reinterpret_cast<LPARAM>(&tip)); }
    visibleTabs_.clear();
    for (size_t i = 0; i < tabs_.size(); ++i) if (i < tabRects_.size() && tabVisible(i)) visibleTabs_.push_back(i);
    tabTools_ = visibleTabs_.size();
    for (size_t j = 0; j < visibleTabs_.size(); ++j) { TOOLINFOW tip{}; tip.cbSize = sizeof(tip); tip.uFlags = TTF_SUBCLASS; tip.hwnd = window_; tip.uId = 100 + j; tip.rect = tabBounds(visibleTabs_[j]); tip.lParam = tabs_[visibleTabs_[j]].terminalId.empty() ? 0 : reinterpret_cast<LPARAM>(terminal_.dockWindow(terminalIndex(tabs_[visibleTabs_[j]].terminalId))); tip.lpszText = LPSTR_TEXTCALLBACKW; SendMessageW(tooltips_, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&tip)); }
    InvalidateRect(window_, nullptr, FALSE);
}
void ProjectRuntime::Impl::saveTab() {
    for (int group = 0; group < groupCount(); ++group) {
        const auto index = groupTab(group); auto& view = viewers_[group];
        if (index >= tabs_.size() || !tabs_[index].terminalId.empty() || !view.hasDocument()) continue;
        auto& tab = tabs_[index]; (tab.diff ? tab.diffView : tab.fileView) = view.sessionState();
        if (view.buffer()) tab.buffer = view.buffer();
    }
    keepModifiedEditorTabs(tabs_);
    for (auto& tab : tabs_) if (tab.navigation) rememberEditorTab(tab);
}
std::shared_ptr<EditBuffer> ProjectRuntime::Impl::shareBuffer(const ResourceId& path, std::shared_ptr<EditBuffer> loaded) {
    // Each pane reads its own window of a large file, and a window's buffer
    // stays with the tab that edits it, so only whole-file buffers are shared.
    std::shared_ptr<EditBuffer> buffer;
    for (const auto& tab : tabs_) if (tab.path == path && tab.buffer && !tab.buffer->window) { buffer = tab.buffer; break; }
    if (!buffer) buffer = std::move(loaded);
    else if (loaded && !buffer->dirty() && !buffer->saving && (buffer->baseline != loaded->baseline || buffer->fileVersion != loaded->fileVersion)) {
        *buffer = std::move(*loaded);
        for (auto& view : viewers_) if (view.buffer() == buffer) view.refreshBuffer(true);
    }
    // Never drop a window's unsaved edits for the shared buffer.
    if (buffer) for (auto& tab : tabs_) if (tab.path == path && !tab.binaryShown && tab.comparePath.empty() && !tab.allChanges && (tab.diffKind == GitDiffKind::Automatic || tab.diffKind == GitDiffKind::Changes) &&
        !(tab.buffer && tab.buffer->window && (tab.buffer->dirty() || tab.buffer->saving))) tab.buffer = buffer;
    keepModifiedEditorTabs(tabs_);
    return buffer;
}
bool ProjectRuntime::Impl::toggleBinaryView(int group) {
    const size_t index = groupTab(group);
    if (index >= tabs_.size()) return false;
    auto& tab = tabs_[index];
    if (!tab.terminalId.empty() || tab.diff || !tab.comparePath.empty() || tab.diffKind == GitDiffKind::Commit || tab.diffKind == GitDiffKind::Compare || !tab.binaryToggle) return false;
    if (tab.buffer && (tab.buffer->dirty() || tab.buffer->saving)) { status(L"Save or undo your changes before switching to the binary view."); return true; }
    saveTab();
    auto& target = tabs_[index];
    target.binaryView = !target.binaryShown; target.fileView = {}; target.buffer.reset(); target.searchTarget.reset();
    loadTab(false, group, false);
    return true;
}
bool ProjectRuntime::Impl::saveFile(size_t index, bool wait) {
    if (gitDiscardPending_ || gitStashPending_ || gitCommitPending_) {
        if (wait) { gitWorker_->drain(); gitWorker_->dispatch(); }
        if (gitDiscardPending_ || gitStashPending_ || gitCommitPending_) { status(L"Git operation in progress. Save again when it finishes."); return false; }
    }
    if (renamePending_) { if (wait) { worker_->drain(); worker_->dispatch(); } else { status(L"Rename in progress. Save again when it finishes."); return false; } }
    saveTab(); if (index >= tabs_.size()) return true;
    const auto buffer = tabs_[index].buffer; const auto path = tabs_[index].path;
    if (!buffer) return true;
    if (wait && buffer->saving) { (buffer->window ? spliceWorker_ : worker_)->drain(); (buffer->window ? spliceWorker_ : worker_)->dispatch(); }
    if (!buffer->dirty()) return true;
    if (buffer->saving) return false;
    if (path.wsl() && (!connected_ || provider_->state() != ConnectionState::Ready)) { status(L"Reconnect WSL before saving. Your edits have been kept."); return false; }
    if (buffer->window) return saveWindow(buffer, path, wait);
    const auto bytes = buffer->encoded(), text = buffer->document.text, baseline = buffer->baseline;
    buffer->saving = true;
    worker_->submit(L"save:" + pathKey(path), [this, path, buffer, bytes, text, baseline, version = buffer->fileVersion, provider = fileProvider(path)] {
        const auto result = provider->saveFile(path, bytes, version, baseline);
        const auto error = result.error;
        worker_->complete([this, path, buffer, bytes, text, error, version = result.version] {
            buffer->saving = false;
            if (error.empty()) { buffer->saved(bytes, text); buffer->fileVersion = version; status(L"Saved " + path.filename().native()); refreshGit(); }
            else { status(L"Save failed: " + path.filename().native()); MessageBoxW(window_, (path.native() + L"\n\n" + error).c_str(), L"Poppy — Save", MB_OK | MB_ICONWARNING); }
            updateTabs(false); for (auto& view : viewers_) InvalidateRect(view.window(), nullptr, FALSE);
        });
    });
    if (wait) { worker_->drain(); worker_->dispatch(); return !buffer->dirty(); }
    return true;
}
bool ProjectRuntime::Impl::saveWindow(const std::shared_ptr<EditBuffer>& buffer, const ResourceId& path, bool wait) {
    const auto bytes = buffer->encoded(), text = buffer->document.text;
    const auto splice = buffer->windowSplice(bytes);
    buffer->saving = true;
    status(L"Saving " + path.filename().native() + L" · copying " + formatByteSize(splice.fileBytes) + L"…");
    for (auto& view : viewers_) if (view.buffer() == buffer && view.statusChanged) view.statusChanged();
    // Jobs with one key replace each other while queued. Two windows of one
    // file saved together each run; the later one reports the conflict.
    spliceWorker_->submit(L"splice:" + std::to_wstring(++spliceSerial_), [this, path, buffer, bytes, text, splice, version = buffer->fileVersion, provider = fileProvider(path)] {
        const auto result = provider->spliceFile(path, splice, version);
        spliceWorker_->complete([this, path, buffer, bytes, text, error = result.error, version = result.version] {
            buffer->saving = false;
            if (error.empty()) {
                buffer->savedWindow(bytes, text); buffer->fileVersion = version;
                // The saved bytes moved every line after the window.
                recountFileLines(path, buffer->document.fileBytes);
                status(L"Saved " + path.filename().native()); refreshGit();
            } else { status(L"Save failed: " + path.filename().native()); MessageBoxW(window_, (path.native() + L"\n\n" + error).c_str(), L"Poppy — Save", MB_OK | MB_ICONWARNING); }
            updateTabs(false);
            for (auto& view : viewers_) {
                if (view.buffer() == buffer) view.refreshWindow();
                InvalidateRect(view.window(), nullptr, FALSE);
            }
        });
    });
    if (wait) { spliceWorker_->drain(); spliceWorker_->dispatch(); return !buffer->dirty(); }
    return true;
}
void ProjectRuntime::Impl::recountFileLines(const ResourceId& path, uint64_t fileBytes) {
    const auto found = lineCounts_.find(pathKey(path));
    if (found != lineCounts_.end()) {
        if (found->second.cancel) *found->second.cancel = true;
        lineCounts_.erase(found);
    }
    countFileLines(path, fileBytes);
}
bool ProjectRuntime::Impl::confirmTab(size_t index) {
    saveTab(); if (index >= tabs_.size()) return true;
    const auto buffer = tabs_[index].buffer;
    if (!buffer) return true;
    if (buffer->saving) { (buffer->window ? spliceWorker_ : worker_)->drain(); (buffer->window ? spliceWorker_ : worker_)->dispatch(); }
    if (!buffer->dirty()) return true;
    const auto answer = MessageBoxW(window_, (L"Save changes to " + tabs_[index].path.filename().native() + L"?").c_str(), L"Poppy", MB_YESNOCANCEL | MB_ICONQUESTION);
    return answer == IDNO || (answer == IDYES && saveFile(index, true));
}
bool ProjectRuntime::Impl::hoverFileDrop(POINT screen) {
    fileDropGroup_ = -1;
    if (root_.empty() || !active_) return false;
    ScreenToClient(window_, &screen);
    for (const auto& pane : dockGeometry_.panes) {
        const auto& group = editorGroups_[pane.group];
        const auto index = groupTab(pane.group);
        if (PtInRect(&group.tabs, screen) ||
            (PtInRect(&group.body, screen) && (index >= tabs_.size() || tabs_[index].terminalId.empty()))) {
            fileDropGroup_ = pane.group; return true;
        }
    }
    // Outside the editor, a drop can still open folders as projects (and files
    // in the focused group), but a terminal keeps the drop out of its view.
    ClientToScreen(window_, &screen);
    return !terminal_.contains(WindowFromPoint(screen));
}
void ProjectRuntime::Impl::dropFiles(const std::vector<std::wstring>& files) {
    if (files.empty()) return;
    // -1: dropped outside the editor groups; files then open in the focused group.
    const int group = fileDropGroup_;
    // Checking Shell paths can touch a network share; keep that work off the UI thread.
    worker_->submit(L"file-drop:" + std::to_wstring(nextId_++), [this, files, group] {
        std::vector<ResourceId> paths;
        std::vector<fs::path> folders;
        for (const auto& file : files) {
            const auto attributes = GetFileAttributesW(file.c_str());
            // A dropped folder opens as a project; the Workspace resolves
            // \\wsl.localhost\… folders to their WSL distribution.
            if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY)) { folders.push_back(fs::path(file)); continue; }
            // ResourceId keeps the \\host of a UNC path (\\wsl.localhost\…), which
            // std::filesystem normalization drops under MinGW.
            paths.push_back(ResourceId(fs::path(file)).lexically_normal());
        }
        worker_->complete([this, paths = std::move(paths), folders = std::move(folders), group] {
            if (!paths.empty()) openDroppedFiles(paths, group);
            // Opening a project selects it, so open folders after the files.
            if (owner_ && owner_->openFolder) for (const auto& folder : folders) owner_->openFolder(folder);
        });
    });
}
void ProjectRuntime::Impl::openDroppedFiles(const std::vector<ResourceId>& paths, int group) {
    endTabDrag(); saveTab();
    const int destination = dock_.pane(group) ? group : dock_.pane(focusedGroup_) ? focusedGroup_ : dock_.topGroup();
    std::set<int> changed;
    for (auto path : paths) {
        // Open File Explorer's WSL UNC alias through the project's own
        // connection: it reuses project tabs, and files outside the
        // project folder in the same distribution save through WSL too.
        const auto projectPath = explorerClipboardPath(path.native(), root_);
        if (projectPath.wsl() && projectPath.sameAuthority(root_)) path = projectPath;
        const auto index = openEditorDroppedFile(tabs_, path, destination);
        focusedGroup_ = tabs_[index].group;
        for (auto& tab : tabs_) if (tab.group == focusedGroup_) tab.displayed = false;
        tabs_[index].displayed = true; activeTab_ = index; changed.insert(focusedGroup_);
    }
    layout();
    for (const int target : changed) loadTab(false, target);
    if (active_) SetFocus(selectedWindow());
    recordEditorNavigation();
    if (owner_ && owner_->changed) owner_->changed();
}
void ProjectRuntime::Impl::openFile(const ResourceId& path, bool diff, bool revealExplorer) {
    if (path.empty()) { status(L"This filename cannot be represented as UTF-8 and cannot be opened or renamed."); return; }
    endTabDrag();
    const auto key = pathKey(path);
    const auto found = std::find_if(tabs_.begin(), tabs_.end(), [&](const Tab& tab) { return tab.comparePath.empty() && tab.diffKind == GitDiffKind::Automatic && pathKey(tab.path) == key; });
    size_t index = static_cast<size_t>(found - tabs_.begin());
    if (found != tabs_.end() && index == activeTab_ && (!diff || found->diff)) {
        if (revealExplorer) revealActiveFile();
        updateTabs(); recordEditorNavigation(); return;
    }
    saveTab();
    if (found == tabs_.end()) { Tab tab; tab.path = path; tab.diff = diff; index = openEditorFilePreview(tabs_, std::move(tab), dock_, focusedGroup_); }
    else if (diff) found->diff = true;
    if (index >= tabs_.size()) { status(L"Cannot open file: too many tab groups."); return; }
    focusedGroup_ = tabs_[index].group; for (auto& tab : tabs_) if (tab.group == focusedGroup_) tab.displayed = false; tabs_[index].displayed = true; activeTab_ = index; layout(); loadTab(false, focusedGroup_, revealExplorer);
    recordEditorNavigation();
}
void ProjectRuntime::Impl::openContentResult(const ContentMatch& match, const ContentSearchOptions& options) {
    const auto path = (root_ / std::string_view(match.relative)).lexically_normal();
    if (!root_.contains(path)) { status(L"Invalid search result path."); return; }
    endTabDrag(); saveTab();
    auto found = std::find_if(tabs_.begin(), tabs_.end(), [&](const Tab& tab) { return tab.comparePath.empty() && tab.diffKind == GitDiffKind::Automatic && tab.path == path; });
    size_t index = static_cast<size_t>(found - tabs_.begin());
    if (found == tabs_.end()) { Tab tab; tab.path = path; index = openEditorFilePreview(tabs_, std::move(tab), dock_, focusedGroup_); }
    if (index >= tabs_.size()) { status(L"Cannot open file: too many tab groups."); return; }
    auto& tab = tabs_[index]; tab.diff = false; tab.searchTarget = match; tab.searchQuery = options.query; tab.searchMatchCase = options.matchCase; tab.searchRegex = options.regex;
    focusedGroup_ = tab.group;
    for (auto& current : tabs_) if (current.group == focusedGroup_) current.displayed = false;
    tab.displayed = true; activeTab_ = index; layout(); loadTab(false, focusedGroup_); SetFocus(selectedWindow());
    recordEditorNavigation();
}
void ProjectRuntime::Impl::applyContentResult(size_t index) {
    if (index >= tabs_.size() || !tabs_[index].searchTarget) return;
    auto& tab = tabs_[index]; const auto match = *tab.searchTarget; tab.searchTarget.reset();
    if (!viewers_[tab.group].selectSearch(match.begin, match.end, tab.searchQuery, tab.searchMatchCase, tab.searchRegex))
        status(L"File changed since the search. Press F5 in Search to refresh the results.");
}
void ProjectRuntime::Impl::openGitDiff(const ResourceId& path, GitDiffKind kind, std::string revision, bool allChanges, ResourceId root, bool fullContext) {
    if (path.empty()) return;
    endTabDrag(); saveTab();
    Tab target; target.path = path; target.diff = !fullContext; target.diffKind = kind; target.revision = std::move(revision); target.allChanges = allChanges; target.gitRoot = std::move(root);
    const size_t index = openEditorFilePreview(tabs_, std::move(target), dock_, focusedGroup_);
    if (index >= tabs_.size()) { status(L"Cannot open diff: too many tab groups."); return; }
    focusedGroup_ = tabs_[index].group;
    for (auto& tab : tabs_) if (tab.group == focusedGroup_) tab.displayed = false;
    tabs_[index].displayed = true; activeTab_ = index; layout(); loadTab();
    recordEditorNavigation();
}
void ProjectRuntime::Impl::recordEditorNavigation() {
    if (!active_ || restoringProject_ || activeTab_ >= tabs_.size() || !owner_ || !owner_->activated) return;
    auto& tab = tabs_[activeTab_];
    if (!tab.terminalId.empty()) {
        if (owner_->activated) owner_->activated({0, {}, tab.terminalId});
        return;
    }
    if (!tab.navigation) {
        rememberEditorTab(tab);
        navigationTabs_.erase(std::remove_if(navigationTabs_.begin(), navigationTabs_.end(), [](const auto& item) { return item.expired(); }), navigationTabs_.end());
        navigationTabs_.push_back(tab.navigation);
    } else rememberEditorTab(tab);
    owner_->activated({0, tab.navigation, {}});
}
void ProjectRuntime::Impl::selectTab(size_t index) {
    endTabDrag();
    if (index >= tabs_.size()) return;
    if (index == activeTab_ && tabs_[index].displayed && tabs_[index].group == focusedGroup_) {
        if (!IsWindowVisible(selectedWindow())) { terminalVisible_ = true; layout(); }
        revealActiveFile(); recordEditorNavigation(); return;
    }
    saveTab(); focusedGroup_ = tabs_[index].group;
    if (std::none_of(dockGeometry_.panes.begin(), dockGeometry_.panes.end(), [this](const DockPlacement& pane) { return pane.group == focusedGroup_; })) terminalVisible_ = true;
    for (auto& tab : tabs_) if (tab.group == focusedGroup_) tab.displayed = false;
    tabs_[index].displayed = true; activeTab_ = index; updateTabs(); loadTab();
    recordEditorNavigation();
}
void ProjectRuntime::Impl::closeTab(size_t index) {
    closeTabs({index});
}
void ProjectRuntime::Impl::closeTabs(const std::vector<size_t>& indices) {
    endTabDrag();
    std::vector<bool> closing(tabs_.size(), false);
    for (const auto index : indices) if (index < tabs_.size() && !tabs_[index].pinned) closing[index] = true;
    if (std::none_of(closing.begin(), closing.end(), [](bool value) { return value; })) return;
    // Finish every save/discard decision before removing tabs. Cancel or a
    // failed save leaves the whole set open, including its unsaved buffers.
    std::set<const EditBuffer*> confirmed;
    for (size_t i = 0; i < tabs_.size(); ++i) if (closing[i] && (!tabs_[i].buffer || confirmed.insert(tabs_[i].buffer.get()).second) && !confirmTab(i)) return;
    saveTab(); bool active = false;
    std::vector<std::string> terminalIds;
    for (size_t i = 0; i < tabs_.size(); ++i) if (closing[i] && !tabs_[i].terminalId.empty()) terminalIds.push_back(tabs_[i].terminalId);
    for (int group = 0; group < groupCount(); ++group) {
        const auto selected = groupTab(group);
        if (selected >= tabs_.size() || !closing[selected]) continue;
        active = true;
        size_t replacement = tabs_.size();
        for (size_t i = 0; i < tabs_.size(); ++i) if (tabs_[i].group == group && !closing[i]) { replacement = i; if (i >= selected) break; }
        if (replacement < tabs_.size()) tabs_[replacement].displayed = true;
    }
    for (size_t i = tabs_.size(); i-- > 0;) if (closing[i]) {
        const auto key = tabKey(tabs_[i]);
        for (const auto& weak : navigationTabs_) if (const auto entry = weak.lock())
            if (tabKey(entry->tab) == key) entry->closed = true;
        tabs_.erase(tabs_.begin() + static_cast<std::ptrdiff_t>(i));
    }
    syncingTerminals_ = true;
    for (const auto& id : terminalIds) { const auto index = terminalIndex(id); if (index < terminal_.dockCount()) terminal_.dockClose(index); }
    syncingTerminals_ = false;
    syncTerminalTabs(); pruneGroups();
    layout();
    if (active) {
        pendingExplorerFile_.clear();
        for (auto& serial : serial_) ++serial;
        if (!tabs_.empty()) { loadGroups(); }
        else { viewer().message(L"Select a file on the left.\n\nEdit here and save with Ctrl+S, or use your AI CLI in the terminal."); status(L"Ready"); }
    }
    SetFocus(selectedWindow());
    recordEditorNavigation();
}
void ProjectRuntime::Impl::toggleTabPin(size_t index) {
    endTabDrag();
    if (index >= tabs_.size()) return;
    saveTab();
    const auto activeKey = tabKey(tabs_[activeTab_]);
    auto tab = std::move(tabs_[index]);
    tabs_.erase(tabs_.begin() + static_cast<std::ptrdiff_t>(index));
    tab.pinned = !tab.pinned;
    tab.preview = false;
    const auto position = std::find_if(tabs_.begin(), tabs_.end(), [&](const Tab& value) { return value.group == tab.group && !value.pinned; });
    tabs_.insert(position, std::move(tab));
    activeTab_ = static_cast<size_t>(std::find_if(tabs_.begin(), tabs_.end(), [&](const Tab& value) { return tabKey(value) == activeKey; }) - tabs_.begin());
    layout();
}
void ProjectRuntime::Impl::tabMenu(POINT screen) {
    endTabDrag();
    if (screen.x != -1 || screen.y != -1) {
        auto local = screen; ScreenToClient(window_, &local);
        for (int group = 0; group < groupCount(); ++group) if (PtInRect(&editorGroups_[group].add, local) || PtInRect(&editorGroups_[group].dropdown, local)) {
            focusedGroup_ = group; terminal_.dockAdd(group, true, screen); return;
        }
    }
    if (tabs_.empty()) return;
    size_t index;
    if (screen.x == -1 && screen.y == -1) {
        updateTabs(); index = activeTab_;
        if (index >= tabs_.size()) return;
        const auto rect = tabBounds(index);
        screen = {rect.left, rect.bottom}; ClientToScreen(window_, &screen);
    } else {
        auto point = screen; ScreenToClient(window_, &point); index = tabAt(point);
        if (index >= tabs_.size()) return;
    }
    if (index >= tabs_.size()) return;
    const auto terminalId = tabs_[index].terminalId;
    const auto path = tabs_[index].path;
    const auto key = tabKey(tabs_[index]);
    const auto absolutePath = editorTabPathText(tabs_[index], root_, false);
    const auto relativePath = editorTabPathText(tabs_[index], root_, true);
    const bool pinned = tabs_[index].pinned;
    const int group = tabs_[index].group;
    bool closeOthers = false, closeAll = false;
    for (size_t i = 0; i < tabs_.size(); ++i) if (tabs_[i].group == group && !tabs_[i].pinned) {
        closeAll = true;
        if (i != index) closeOthers = true;
    }
    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    AppendMenuW(menu, MF_STRING, 1, pinned ? L"Unpin tab" : L"Pin tab");
    if (!terminalId.empty()) AppendMenuW(menu, MF_STRING, 9, L"Rename terminal");
    if (absolutePath) AppendMenuW(menu, MF_STRING, 7, L"Copy Path");
    if (relativePath) AppendMenuW(menu, MF_STRING, 8, L"Copy Relative Path");
    if (terminalId.empty() && !tabs_[index].allChanges && tabs_[index].diffKind != GitDiffKind::Commit && tabs_[index].diffKind != GitDiffKind::Compare) {
        AppendMenuW(menu, MF_STRING, 4, L"Reveal in File Explorer");
        AppendMenuW(menu, MF_STRING, 3, L"Open with Default Application");
    }
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING | (pinned ? MF_GRAYED : 0), 2, L"Close tab");
    AppendMenuW(menu, MF_STRING | (closeOthers ? 0 : MF_GRAYED), 5, L"Close Others");
    AppendMenuW(menu, MF_STRING | (closeAll ? 0 : MF_GRAYED), 6, L"Close All");
    const UINT command = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, screen.x, screen.y, 0, window_, nullptr);
    DestroyMenu(menu);
    const auto found = std::find_if(tabs_.begin(), tabs_.end(), [&](const Tab& tab) { return tabKey(tab) == key; });
    if (found != tabs_.end()) {
        index = static_cast<size_t>(found - tabs_.begin());
        if (command == 1) toggleTabPin(index);
        else if (command == 2) closeTab(index);
        else if (command == 9) {
            const auto terminal = terminalIndex(terminalId);
            if (terminal < terminal_.dockCount()) terminal_.dockRename(terminal, tabBounds(index));
        }
        else if (command == 3) openWithDefaultApp(path);
        else if (command == 4) revealInFileExplorer(path);
        else if ((command == 7 && absolutePath) || (command == 8 && relativePath)) {
            if (!copyText(window_, command == 7 ? *absolutePath : *relativePath))
                MessageBoxW(window_, L"Cannot write the path to the clipboard. Try again.", L"Poppy — Clipboard", MB_OK | MB_ICONWARNING);
        }
        else if (command == 5 || command == 6) {
            std::vector<size_t> indices;
            for (size_t i = 0; i < tabs_.size(); ++i)
                if (tabs_[i].group == tabs_[index].group && (command == 6 || i != index)) indices.push_back(i);
            closeTabs(indices);
        }
    }
}
void ProjectRuntime::Impl::loadFileWindow(int group, uint64_t offset) {
    const auto index = groupTab(group);
    auto& view = viewers_[group];
    if (index >= tabs_.size() || !view.tailPreview()) { view.cancelFileWindowRequest(); return; }
    const auto& tab = tabs_[index];
    if (tab.diff || !tab.comparePath.empty() || !tab.terminalId.empty()) { view.cancelFileWindowRequest(); return; }
    const auto path = tab.path;
    if (path.wsl() && !connected_) {
        view.cancelFileWindowRequest(); status(L"WSL disconnected. Press F5 to reconnect."); return;
    }
    const auto serial = ++serial_[group], generation = generation_;
    // Reuse the pane's file queue: queued thumb movements collapse to the
    // latest request, and completions from older reads cannot replace it.
    worker_->submit(L"file:" + std::to_wstring(group), [this, group, path, offset, serial, generation, provider = fileProvider(path)] {
        std::shared_ptr<FileResult> result;
        try { result = readDocument(*provider, path, FileReadMode::Window, offset); }
        catch (const std::exception& error) { result = std::make_shared<FileResult>(); result->error = wide(error.what()); }
        worker_->complete([this, group, path, offset, serial, generation, result] {
            if (generation != generation_ || serial != serial_[group]) return;
            const auto index = groupTab(group);
            auto& view = viewers_[group];
            if (index >= tabs_.size() || tabs_[index].path != path || !view.tailPreview()) { view.cancelFileWindowRequest(); return; }
            // Edits made while the read was in flight stay in this window.
            if (view.buffer() && (view.buffer()->dirty() || view.buffer()->saving)) { view.cancelFileWindowRequest(); return; }
            const auto buffer = shareBuffer(path);
            if (buffer && (buffer->dirty() || buffer->saving)) {
                view.cancelFileWindowRequest(); view.edit(buffer, path);
                status(L"Unsaved changes kept  ·  Ctrl+S: save"); return;
            }
            if (!result->document || !result->document->tail) {
                view.cancelFileWindowRequest(); status(L"Large file read failed: " + result->error); return;
            }
            tabs_[index].buffer.reset(); tabs_[index].searchTarget.reset();
            view.showFileWindow(result->document, path, offset, result->buffer);
            countFileLines(path, result->document->fileBytes);
            status(largeFileStatus(*result));
            // Watch events may have arrived while navigation held the old
            // snapshot. Catch up once at EOF even if the writer has stopped.
            if (!view.tailPaused()) loadTab(true, group);
        });
    });
}
void ProjectRuntime::Impl::publishLineIndex(const ResourceId& path) {
    const auto found = lineCounts_.find(pathKey(path));
    for (int group = 0; group < static_cast<int>(viewers_.size()); ++group) {
        const auto index = groupTab(group);
        if (index >= tabs_.size() || tabs_[index].path != path || !viewers_[group].tailPreview()) continue;
        if (found == lineCounts_.end()) viewers_[group].setLineIndex(nullptr, false);
        else viewers_[group].setLineIndex(found->second.index, found->second.cancel != nullptr);
    }
}
void ProjectRuntime::Impl::countFileLines(const ResourceId& path, uint64_t fileBytes) {
    // Forget counts for files that no tab shows any more.
    for (auto it = lineCounts_.begin(); it != lineCounts_.end();) {
        const bool open = std::any_of(tabs_.begin(), tabs_.end(), [&](const auto& tab) { return tab.path == it->second.path && tab.terminalId.empty(); });
        if (open) { ++it; continue; }
        if (it->second.cancel) *it->second.cancel = true;
        it = lineCounts_.erase(it);
    }
    if (fileBytes > maxLineIndexBytes) { publishLineIndex(path); return; }
    const auto key = pathKey(path);
    auto& count = lineCounts_[key];
    count.path = path;
    // A running count catches up with later appends when it finishes.
    if (count.cancel || (count.index && count.index->bytes == fileBytes) || (!count.index && count.failedBytes == fileBytes)) { publishLineIndex(path); return; }
    // Appends keep the counted prefix. A smaller file was rewritten.
    if (count.index && count.index->bytes > fileBytes) count.index.reset();
    const auto previous = count.index;
    const auto from = previous ? previous->bytes / lineIndexChunkBytes * lineIndexChunkBytes : 0;
    auto cancel = std::make_shared<std::atomic<bool>>(false);
    count.cancel = cancel;
    publishLineIndex(path);
    lineWorker_->submit(L"lines:" + key, [this, path, key, from, previous, cancel, fileBytes, provider = fileProvider(path)] {
        const auto cancelled = [this, cancel] { return cancel->load() || lineWorker_->cancellation()->load(); };
        auto scan = provider->scanLines(path, from, cancelled);
        std::optional<FileLineIndex> merged;
        if (scan.error.empty()) {
            merged = mergeFileLines(previous.get(), scan.scan);
            // The prefix no longer matches, e.g. a rewritten byte order mark.
            if (!merged && from) {
                scan = provider->scanLines(path, 0, cancelled);
                if (scan.error.empty()) merged = mergeFileLines(nullptr, scan.scan);
            }
        }
        auto index = merged ? std::make_shared<const FileLineIndex>(std::move(*merged)) : nullptr;
        lineWorker_->complete([this, path, key, cancel, fileBytes, index] {
            const auto found = lineCounts_.find(key);
            if (found == lineCounts_.end() || found->second.cancel != cancel) return;
            auto& count = found->second;
            count.cancel.reset();
            if (index) { count.index = index; count.failedBytes = UINT64_MAX; }
            else { count.index.reset(); count.failedBytes = fileBytes; }
            publishLineIndex(path);
            // The file may have grown while it was being counted.
            if (!index) return;
            for (int group = 0; group < static_cast<int>(viewers_.size()); ++group) {
                const auto tab = groupTab(group);
                const auto document = viewers_[group].document();
                if (tab < tabs_.size() && tabs_[tab].path == path && viewers_[group].tailPreview() && document && document->fileBytes != index->bytes) {
                    countFileLines(path, document->fileBytes); break;
                }
            }
        });
    });
}
void ProjectRuntime::Impl::loadTab(bool preserve, int group, bool revealExplorer) {
    if (group < 0) group = focusedGroup_;
    // Watching an actively written file must not invalidate a pending scroll
    // read, or replace the snapshot being read away from EOF.
    if (preserve && viewers_[group].tailPaused()) return;
    // Background reloads must not restart a Git diff that is still loading:
    // its result would be discarded, so steady file changes could keep the
    // pane loading. The running load reloads once after it is shown.
    if (preserve) {
        const auto current = groupTab(group);
        if (current < tabs_.size() && diffLoads_[group].defer(serial_[group], diffLoadKey(tabs_[current]))) return;
    }
    ++serial_[group];
    if (!preserve && group == focusedGroup_ && revealExplorer) revealActiveFile();
    waitingForGit_[group] = false;
    const size_t index = groupTab(group); if (index >= tabs_.size()) { viewers_[group].message(L"Select a file."); return; }
    preserve = preserve && viewers_[group].hasDocument();
    const auto& tab = tabs_[index];
    if (!tab.terminalId.empty()) { viewers_[group].message(L""); return; }
    const auto path = tab.path;
    if (!tab.comparePath.empty()) {
        const auto comparison = tab.comparePath;
        if ((path.wsl() || comparison.wsl()) && !connected_) { viewers_[group].message(L"WSL disconnected. Press F5 to reconnect.", path); return; }
        const auto snapshot = [this](const ResourceId& file) -> std::shared_ptr<const Document> {
            for (const auto& tab : tabs_) if (tab.path == file && tab.buffer && !tab.buffer->window && (tab.buffer->dirty() || tab.buffer->saving))
                return std::make_shared<Document>(tab.buffer->document);
            return {};
        };
        const auto before = snapshot(comparison), after = snapshot(path);
        const auto state = tab.diffView; const auto serial = serial_[group], generation = generation_;
        if (!preserve) viewers_[group].loading(L"Loading file comparison…", path);
        worker_->submit(L"file:" + std::to_wstring(group), [this, group, path, comparison, before, after, state, serial, generation, preserve, leftProvider = fileProvider(comparison), rightProvider = fileProvider(path)] {
            const auto left = before ? nullptr : readDocument(*leftProvider, comparison);
            const auto right = after ? nullptr : readDocument(*rightProvider, path);
            const auto leftDocument = before ? before : left->document, rightDocument = after ? after : right->document;
            const auto error = !leftDocument ? comparison.filename().native() + L": " + (left->error.empty() ? L"Only text files can be compared." : left->error) :
                !rightDocument ? path.filename().native() + L": " + (right->error.empty() ? L"Only text files can be compared." : right->error) : std::wstring{};
            auto document = error.empty() ? std::make_shared<DiffDocument>(workingDiff(*leftDocument, *rightDocument)) : nullptr;
            worker_->complete([this, group, path, document, error, state, serial, generation, preserve] {
                if (generation != generation_ || serial != serial_[group]) return;
                if (!error.empty()) { viewers_[group].message(error, path); status(L"File comparison unavailable"); return; }
                viewers_[group].showDiff(document, path, preserve); if (!preserve) viewers_[group].restore(state);
                status(L"File comparison · READ ONLY · F7: split / inline");
            });
        });
        return;
    }
    if (!tab.diff && tab.diffKind != GitDiffKind::Commit && tab.diffKind != GitDiffKind::Compare && isVideoExtension(path.extension().native())) {
        // WebView2 streams the file itself. Reloading the playing video on a
        // file change would restart it.
        if (preserve && viewers_[group].video()) return;
        if (path.wsl() && !connected_) { viewers_[group].message(connecting_ ? L"Connecting to WSL…" : L"WSL disconnected. Press F5 to reconnect.", path); return; }
        tabs_[index].buffer.reset();
        viewers_[group].showVideo(path);
        status(L"Video: " + path.filename().native() + L"  ·  READ ONLY");
        return;
    }
    if (!tab.allChanges && (tab.diffKind == GitDiffKind::Automatic || tab.diffKind == GitDiffKind::Changes)) shareBuffer(path);
    const auto state = tab.diff ? tab.diffView : tab.fileView;
    const auto serial = serial_[group], generation = generation_;
    if (!tab.diff && tab.buffer && (tab.buffer->dirty() || tab.buffer->saving)) {
        viewers_[group].edit(tab.buffer, path, preserve); if (!preserve) viewers_[group].restore(state);
        refreshEditorGit(group);
        status(L"Unsaved changes kept  ·  Ctrl+S: save"); applyContentResult(index); return;
    }
    if (tab.diff && tab.buffer && tab.diffBefore && (tab.buffer->dirty() || tab.buffer->saving)) {
        viewers_[group].editDiff(tab.buffer, tab.diffBefore, path, preserve); if (!preserve) viewers_[group].restore(state);
        preserve = true;
    }
    if (path.wsl() && !connected_) { if (!viewers_[group].hasDocument()) viewers_[group].message(connecting_ ? L"Connecting to WSL…" : L"WSL disconnected. Press F5 to reconnect.", path); return; }
    // Retain only tab metadata and view positions; reload the active document.
    if (!preserve) viewers_[group].loading(tab.diff ? L"Loading Git diff…" : L"Loading…", path);
    status((tab.diff ? L"Git diff: " : L"") + path.filename().native());
    if (!tab.diff && tab.diffKind != GitDiffKind::Commit && tab.diffKind != GitDiffKind::Compare) {
        if (preserve && viewers_[group].tailPaused()) return;
        const auto mode = preserve && viewers_[group].tailPreview() ? FileReadMode::Tail : FileReadMode::Preview;
        // A file over the preview limit opens at its beginning, or where its
        // tab last showed it. A reload that follows the end, or a tab that
        // followed it, reads the end, also once the file outgrows the limit.
        const uint64_t offset = preserve ? (viewers_[group].followsTail() ? UINT64_MAX : 0) :
            state.file ? (state.file->end ? UINT64_MAX : state.file->top) : 0;
        const auto binaryView = !tab.binaryView ? BinaryView::Auto : *tab.binaryView ? BinaryView::Binary : BinaryView::Text;
        worker_->submit(L"file:" + std::to_wstring(group), [this, group, path, serial, generation, preserve, state, mode, offset, binaryView, provider = fileProvider(path)] {
            auto result = readDocument(*provider, path, mode, offset, binaryView);
            worker_->complete([this, group, result, path, serial, generation, preserve, state] {
                if (generation != generation_ || serial != serial_[group]) return;
                if (viewers_[group].buffer() && (viewers_[group].buffer()->dirty() || viewers_[group].buffer()->saving)) return;
                if (preserve && viewers_[group].tailPaused()) return;
                if (result->document) { auto& shown = tabs_[groupTab(group)]; shown.binaryShown = result->binary; shown.binaryToggle = result->toggle; }
                if (result->document && result->readOnly) {
                    // Another pane's unsaved edits of this file stay in that pane.
                    auto& tab = tabs_[groupTab(group)];
                    tab.buffer.reset(); tab.searchTarget.reset();
                    viewers_[group].show(result->document, path, preserve, false); if (!preserve) viewers_[group].restore(state);
                    status(result->binary ? L"Binary view · " + formatByteSize(result->document->fileBytes) + L"  ·  READ ONLY  ·  Esc: text" :
                        L"Binary file shown as text  ·  READ ONLY  ·  Esc: binary");
                } else if (result->image) {
                    tabs_[groupTab(group)].buffer.reset();
                    viewers_[group].showImage(result->image, path);
                    status(std::to_wstring(result->image->width) + L" × " + std::to_wstring(result->image->height) + L" px  ·  READ ONLY  ·  F6: diff");
                } else if (result->document && result->document->tail) {
                    // Another pane may have edited the shared full document
                    // while this read was in flight. Keep those edits.
                    const auto buffer = shareBuffer(path);
                    if (buffer && (buffer->dirty() || buffer->saving)) {
                        viewers_[group].edit(buffer, path, preserve); if (!preserve) viewers_[group].restore(state);
                        status(L"Unsaved changes kept  ·  Ctrl+S: save"); return;
                    }
                    auto& tab = tabs_[groupTab(group)];
                    tab.buffer.reset(); tab.searchTarget.reset();
                    viewers_[group].showTail(result->document, path, preserve, result->buffer);
                    if (!preserve && state.file) viewers_[group].restore(state);
                    countFileLines(path, result->document->fileBytes);
                    status(largeFileStatus(*result));
                } else if (result->document) {
                    const auto buffer = shareBuffer(path, result->buffer);
                    viewers_[group].edit(buffer, path, preserve); if (!preserve) viewers_[group].restore(state);
                    refreshEditorGit(group);
                    status(std::to_wstring(result->document->lines.size()) + L" lines  ·  Ctrl+S: save  ·  F6: diff" + (result->toggle ? L"  ·  Esc: binary" : L""));
                    applyContentResult(groupTab(group));
                } else if (preserve && viewers_[group].tailPreview()) {
                    status(L"Large file reload failed: " + result->error);
                } else { viewers_[group].message(result->error, path); status(L"Preview unavailable"); }
            });
        });
        return;
    }
    if (!git_) { waitingForGit_[group] = true; viewers_[group].loading(L"Loading Git repository…", path); return; }
    const auto repo = git_->repository(tab.gitRoot.empty() ? path : tab.gitRoot);
    if (!repo || !repo->error.empty() || (!tab.gitRoot.empty() && pathKey(repo->root) != pathKey(tab.gitRoot))) { viewers_[group].message(L"Git repository unavailable for this file. Press F5 to refresh.", path); return; }
    const auto root = tab.gitRoot.empty() ? repo->root : tab.gitRoot;
    const auto kind = tab.diffKind; const auto revision = tab.revision; const auto allChanges = tab.allChanges;
    if (kind == GitDiffKind::Compare) {
        try { gitCompareFilesArguments(revision); }
        catch (const std::exception& error) { viewers_[group].message(wide(error.what()), path); return; }
    }
    const bool fullContext = kind == GitDiffKind::Commit && !tab.diff;
    const bool unsaved = tab.buffer && (tab.buffer->dirty() || tab.buffer->saving);
    const auto roots = git_->roots; const bool treeView = gitTreeView_;
    GitChangeVisibility visibility;
    if (allChanges) {
        const auto prefix = gitVisibilityPrefix(root, kind, revision);
        for (const auto& path : collapsedGitPaths_) if (path.compare(0, prefix.size(), prefix) == 0 && path.size() > prefix.size())
            visibility.collapsedDirectories.insert(path.substr(prefix.size()));
        for (const auto& path : hiddenGitFiles_) if (path.compare(0, prefix.size(), prefix) == 0)
            visibility.hiddenFiles.insert(path.substr(prefix.size()));
    }
    diffLoads_[group].start(serial, diffLoadKey(tab));
    auto load = [this, group, serial, generation, path, root, preserve, state, kind, revision, allChanges, roots, unsaved, treeView, visibility, fullContext] {
        constexpr size_t maxPatchBytes = 4 * 1024 * 1024;
        const auto relative = allChanges ? std::string{} : path.lexically_relative(root).generic_u8string();
        auto readDiff = [&](GitDiffKind scope) {
            std::string previousPath;
            if (!relative.empty() && (scope == GitDiffKind::Commit || scope == GitDiffKind::Compare)) {
                auto files = provider_->git(gitArguments(scope == GitDiffKind::Compare ? gitCompareFilesArguments(revision) : gitCommitFilesArguments(revision)), root, diffWorker_->cancellation());
                if (files.code) return files;
                for (const auto& file : parseGitCommitFiles(files.output)) if (file.path == relative) {
                    if (fullContext && file.state == 'D') return ProcessResult{1, {}, L"This file was deleted in the selected commit and has no revision to display."};
                    previousPath = file.previousPath; break;
                }
            } else if (!relative.empty() && scope == GitDiffKind::Staged) {
                auto status = provider_->git(gitArguments(gitStatusArguments()), root, diffWorker_->cancellation());
                if (status.code) return status;
                for (const auto& entry : parseGitStatus(status.output)) if (entry.path == relative && entry.index == 'R') { previousPath = entry.previousPath; break; }
            }
            if (root.wsl() && !validUtf8(previousPath)) return ProcessResult{1, {}, L"The rename source is not a UTF-8 path."};
            return provider_->git(gitArguments(gitDiffArguments(scope, revision, relative, previousPath)), root, diffWorker_->cancellation());
        };
        auto scope = kind == GitDiffKind::Automatic ? GitDiffKind::Changes : kind;
        auto result = readDiff(scope);
        if (kind == GitDiffKind::Automatic && !unsaved && result.code == 0 && result.output.empty()) { scope = GitDiffKind::Staged; result = readDiff(scope); }
        std::shared_ptr<FileResult> working;
        std::shared_ptr<Document> before;
        if (!allChanges && scope == GitDiffKind::Changes) {
            working = readDocument(*provider_, path);
            // A missing working file remains a read-only deletion preview.
            if (working->document) before = readWorkingBase(*provider_, root, relative, working->document->language, diffWorker_->cancellation());
        }
        std::vector<ResourceId> untracked;
        std::vector<std::wstring> paths;
        if (!result.code && allChanges) {
            // Use the sidebar's input order, including rename destinations and
            // untracked files, before applying its Tree/List layout.
            auto files = provider_->git(gitArguments(scope == GitDiffKind::Compare ? gitCompareFilesArguments(revision) : scope == GitDiffKind::Commit ? gitCommitFilesArguments(revision) : gitStatusArguments()), root, diffWorker_->cancellation());
            if (files.code) { result.code = files.code; result.error = files.error; }
            else if (scope == GitDiffKind::Commit || scope == GitDiffKind::Compare) {
                for (const auto& file : parseGitCommitFiles(files.output)) {
                    if (root.wsl() && (!validUtf8(file.path) || !validUtf8(file.previousPath))) continue;
                    paths.push_back(wide(file.path));
                    if (paths.size() >= maxTreeNodes) break;
                }
            } else for (const auto& entry : parseGitStatus(files.output)) {
                if (scope == GitDiffKind::Staged ? !entry.staged() : !entry.changed()) continue;
                if (root.wsl() && (!validUtf8(entry.path) || !validUtf8(entry.previousPath))) continue;
                const auto file = (root / std::string_view(entry.path)).lexically_normal();
                if (entry.index == '?' && pathKey(gitRepositoryFor(roots, file)) != pathKey(root)) continue;
                paths.push_back(file.lexically_relative(root).generic_wstring());
                if (entry.index == '?') untracked.push_back(file);
                if (paths.size() >= maxTreeNodes) break;
            }
        }
        for (const auto& file : untracked) {
            if (result.code || *diffWorker_->cancellation()) break;
            if (!visibility.visible(file.lexically_relative(root).generic_wstring(), treeView)) continue;
            auto read = provider_->readFile(file);
            if (!read.error.empty()) { result.code = 1; result.error = read.error; break; }
            std::string text, encoding, error;
            const auto name = file.lexically_relative(root).generic_u8string();
            std::string patch;
            if (!decodeText(read.bytes, text, encoding, error)) patch = "diff --git a/" + name + " b/" + name + "\nBinary file or unsupported text encoding\n";
            else patch = untrackedPatch(name, text);
            if (patch.size() > maxPatchBytes || result.output.size() > maxPatchBytes - patch.size()) { result.code = 1; result.error = L"Combined diff exceeds the 4 MiB preview limit."; break; }
            result.output += patch;
        }
        auto doc = std::make_shared<DiffDocument>();
        if (result.code == 0 && static_cast<size_t>(std::count(result.output.begin(), result.output.end(), '\n')) >= maxLines) { result.code = 1; result.error = L"Diff exceeds the 1,000,000-line preview limit."; }
        if (result.code == 0) {
            doc->patch.text = std::move(result.output); indexDiff(*doc, allChanges, true);
            if (allChanges) {
                std::vector<std::string> order, hidden;
                for (const auto& node : buildGitChanges(paths, treeView)) if (!node.directory()) {
                    order.push_back(utf8(node.path));
                    if (!visibility.visible(node.path, treeView)) hidden.push_back(utf8(node.path));
                }
                orderDiffFiles(*doc, order);
                hideDiffFiles(*doc, hidden);
                // The viewer limits unchanged lines to the context the diff options choose.
                titleDiffFiles(*doc);
            }
        }
        std::shared_ptr<Document> revisionDocument;
        if (!result.code && fullContext) {
            auto file = provider_->git(gitArguments(gitRevisionFileArguments(revision, relative)), root, diffWorker_->cancellation());
            if (file.code) { result.code = file.code; result.error = file.error; }
            else {
                auto document = std::make_shared<Document>(); std::string error;
                document->language = path.filename() == L"CMakeLists.txt" ? Language::Config : languageFor(utf8(path.extension().native()));
                if (!decodeText(std::move(file.output), document->text, document->encoding, error)) { result.code = 1; result.error = wide(error); }
                else if (static_cast<size_t>(std::count(document->text.begin(), document->text.end(), '\n')) >= maxLines) {
                    result.code = 1; result.error = L"This revision exceeds the 1,000,000-line preview limit.";
                } else { indexDocument(*document); revisionDocument = std::move(document); }
            }
        }
        const auto error = result.error; const auto code = result.code;
        diffWorker_->complete([this, group, serial, generation, path, doc, code, error, scope, preserve, state, allChanges, working, before, revisionDocument, fullContext] {
            if (generation != generation_ || serial != serial_[group]) return;
            const bool reload = diffLoads_[group].finish();
            const auto show = [&] {
                const auto index = groupTab(group);
                if (before && working && working->buffer) {
                    const auto buffer = shareBuffer(path, working->buffer); tabs_[index].diffBefore = before;
                    viewers_[group].editDiff(buffer, before, path, preserve); if (!preserve) viewers_[group].restore(state);
                    status(L"Working tree diff · Ctrl+S: save · F7: split / inline"); return;
                }
                // Failed or stale refreshes must not replace an unsaved editor.
                if (viewers_[group].buffer() && (viewers_[group].buffer()->dirty() || viewers_[group].buffer()->saving)) return;
                if (fullContext) {
                    if (code) { viewers_[group].message(error, path); status(L"Revision unavailable"); }
                    else {
                        viewers_[group].showRevision(revisionDocument, *doc, path, preserve);
                        if (!preserve) viewers_[group].restore(state);
                        status(std::to_wstring(revisionDocument->lines.size()) + L" lines · Commit revision · READ ONLY");
                    }
                    return;
                }
                if (code) viewers_[group].message(error, path);
                else if (doc->patch.text.empty()) viewers_[group].message(L"No changes to display.", path);
                else if (doc->rows.empty()) viewers_[group].message(L"No text changes to display.", path);
                else { viewers_[group].showDiff(doc, path, preserve); if (!preserve) viewers_[group].restore(state); }
                status((scope == GitDiffKind::Compare ? L"Compare diff · READ ONLY" : scope == GitDiffKind::Commit ? L"Commit diff" : scope == GitDiffKind::Staged ? L"Staged diff" : L"Working tree diff") +
                    std::wstring(allChanges ? L" · All changes" : L"") + L" · F7: split / inline");
            };
            show();
            // Fetch the file changes deferred while this diff was loading.
            if (reload) loadTab(true, group, false);
        });
    };
    diffWorker_->submit(L"diff:" + std::to_wstring(group), [this, group, serial, generation, path, load = std::move(load)] {
        try { load(); }
        catch (const std::exception& failure) {
            // Every load must land; a lost completion would keep the pane loading.
            diffWorker_->complete([this, group, serial, generation, path, error = wide(failure.what())] {
                if (generation != generation_ || serial != serial_[group]) return;
                const bool reload = diffLoads_[group].finish();
                const auto buffer = viewers_[group].buffer();
                if (!buffer || !(buffer->dirty() || buffer->saving)) { viewers_[group].message(error, path); status(L"Git diff unavailable"); }
                if (reload) loadTab(true, group, false);
            });
        }
    });
}
void ProjectRuntime::Impl::refreshEditorGit(int group) {
    const auto request = ++editorGitSerial_[group];
    const auto index = groupTab(group);
    if (index >= tabs_.size() || !tabs_[index].terminalId.empty() || tabs_[index].diff || !viewers_[group].buffer() || viewers_[group].buffer()->window) return;
    const auto path = tabs_[index].path;
    const auto repo = git_ ? git_->repository(path) : nullptr;
    if (!repo || !repo->error.empty() || (root_.wsl() && !connected_)) { viewers_[group].setGitBase({}); return; }
    GitStatusEntry entry; entry.path = path.lexically_relative(repo->root).generic_u8string();
    for (const auto& change : repo->entries) if (change.path == path) {
        entry.index = change.index; entry.worktree = change.worktree; entry.previousPath = change.previousPath; break;
    }
    const auto serial = serial_[group], generation = generation_;
    const auto root = repo->root;
    const auto language = viewers_[group].buffer()->document.language;
    gitWorker_->submit(L"editor-git:" + std::to_wstring(group), [this, group, path, root, entry, language, serial, generation, request] {
        const auto bytes = gitEditorBase(entry, [&](const auto& args) -> std::optional<std::string> {
            const auto result = provider_->git(gitArguments(args), root, gitWorker_->cancellation());
            if (result.code) return {};
            return result.output;
        });
        std::shared_ptr<Document> before;
        if (bytes) {
            auto document = std::make_shared<Document>(); document->language = language; std::string error;
            if (decodeText(*bytes, document->text, document->encoding, error) &&
                static_cast<size_t>(std::count(document->text.begin(), document->text.end(), '\n')) < maxLines) {
                indexDocument(*document); before = std::move(document);
            }
        }
        gitWorker_->complete([this, group, path, serial, generation, request, before] {
            if (generation != generation_ || serial != serial_[group] || request != editorGitSerial_[group]) return;
            const auto index = groupTab(group);
            if (index < tabs_.size() && !tabs_[index].diff && tabs_[index].path == path) viewers_[group].setGitBase(before);
        });
    });
}
void ProjectRuntime::Impl::showDiff() {
    if (activeTab_ >= tabs_.size() || !tabs_[activeTab_].terminalId.empty()) { status(L"Select a file to view its Git diff."); return; }
    auto& tab = tabs_[activeTab_];
    if (!tab.comparePath.empty()) { const auto path = tab.path; openFile(path); return; }
    if (tab.diffKind != GitDiffKind::Automatic) {
        if (!tab.allChanges && tab.diffKind != GitDiffKind::Commit && tab.diffKind != GitDiffKind::Compare) { const auto path = tab.path; openFile(path); }
        else status(L"This Git comparison is read only. F7: split / inline.");
        return;
    }
    if (!tab.diff && (!git_ || !git_->repository(tab.path) || !git_->repository(tab.path)->error.empty())) { status(L"Git repository unavailable. Check Git in the project environment and press F5."); return; }
    saveTab(); tab.diff = !tab.diff; layout(); loadTab();
}
void ProjectRuntime::Impl::refreshGit(bool rescan) {
    if (root_.empty() || (root_.wsl() && !connected_)) return;
    if (rescan) { gitScanDirty_ = true; ++gitScanRevision_; }
    const auto scanRevision = gitScanRevision_;
    const auto generation = generation_; const auto root = root_; const auto cached = gitScanDirty_ ? nullptr : git_;
    // Directory refreshes classify new entries themselves. Git-only updates
    // must also recheck retained entries (ignore rules or the index may change).
    struct IgnoreGroup { ResourceId directory; std::vector<std::string> names; std::vector<uint64_t> ids; };
    std::map<std::wstring, IgnoreGroup> ignoreGroups;
    if (!rescan) for (const auto& pair : nodes_) if (const auto n = node(pair.second); n && !n->unsupported && pair.second != rootItem_) {
        const auto directory = n->path.parent_path();
        auto& group = ignoreGroups[pathKey(directory)]; group.directory = directory;
        group.names.push_back(n->path.filename().u8string()); group.ids.push_back(n->id);
    }
    gitWorker_->submit(L"git", [this, root, generation, cached, scanRevision, ignoreGroups = std::move(ignoreGroups)] {
        auto result = readGitWorkspace(*provider_, root, gitWorker_->cancellation(), cached ? &cached->scan : nullptr);
        std::vector<std::pair<uint64_t, bool>> ignored;
        for (const auto& pair : ignoreGroups) {
            const auto& group = pair.second;
            const auto names = ignoredNames(*provider_, group.directory, group.names, gitWorker_->cancellation());
            for (size_t i = 0; i < group.names.size(); ++i) ignored.emplace_back(group.ids[i], names.count(group.names[i]) != 0);
        }
        gitWorker_->complete([this, generation, result, scanRevision, ignored = std::move(ignored)] {
            if (generation != generation_) return;
            if (scanRevision == gitScanRevision_) gitScanDirty_ = false;
            git_ = result;
            if (const auto repo = selectedRepository()) gitRepository_ = repo->root;
            updateCommitRepositories();
            statusDirty_ = true;
            if (result->repositories.empty()) {
                changes_.clear(); branchesLoaded_ = branchesLoading_ = false; branchError_.clear(); ++branchRequest_;
            }
            {
                Tree::Batch batch(explorer_);
                for (const auto& value : ignored) {
                    const auto found = nodes_.find(value.first);
                    if (found != nodes_.end()) if (const auto n = node(found->second)) n->ignored = value.second;
                }
                for (const auto& pair : nodes_) updateLabel(pair.second);
            }
            updateGitFiles();
            refreshBranches();
            for (int group = 0; group < groupCount(); ++group) {
                // Resuming a load must not restart a reveal cancelled in Explorer.
                if (waitingForGit_[group]) loadTab(false, group, false);
                else refreshEditorGit(group);
            }
            if (!result->error.empty()) status(L"Git: " + result->error);
            else if (!result->warning.empty()) status(L"Git repository scan: " + result->warning);
            else if (result->unsupportedNames) status(L"Some Git filenames are not UTF-8 and cannot be opened.");
            else if (result->truncated) status(L"Git repository scan or change display reached its limit.");
            InvalidateRect(window_, nullptr, FALSE);
        });
    });
}
void ProjectRuntime::Impl::refresh(bool force) {
    if (root_.empty()) return;
    if (root_.wsl() && (!connected_ || provider_->state() != ConnectionState::Ready)) {
        if (force) {
            connectRemote(); saveTab();
            for (int group = 0; group < groupCount(); ++group) {
                const auto index = groupTab(group);
                if (index < tabs_.size() && tabs_[index].terminalId.empty() && !tabs_[index].path.wsl()) loadTab(true, group);
            }
        }
        return;
    }
    const bool files = force || filesDirty_;
    if (files) quickOpen_.refresh();
    filesDirty_ = false;
    if (files) {
        for (const auto& pair : nodes_) if (auto n = node(pair.second); n && n->directory) n->loaded = n->loadFailed = false;
        for (const auto& pair : nodes_) {
            const auto n = node(pair.second); if (!n || !n->expandRequested) continue;
            // CONTEXT shows its .context subtree even while Explorer keeps the ancestors collapsed.
            auto id = pair.second; bool visible = true;
            while (id != explorer_.root()) {
                const auto item = explorer_.item(id); if (!item || !item->parent) break;
                id = item->parent;
                if (const auto parent = explorer_.item(id); parent && !parent->expanded) { visible = false; break; }
            }
            if (visible) requestDirectory(pair.second);
        }
        // Reload the path to the selected .context too.
        if (activeSidebar_ == Sidebar::Context && syncContextTree()) layout(false);
    }
    refreshGit(files);
    const bool showingGitChanges = std::any_of(tabs_.begin(), tabs_.end(), [](const Tab& tab) { return tab.displayed && tab.diff && tab.comparePath.empty() && tab.diffKind != GitDiffKind::Commit && tab.diffKind != GitDiffKind::Compare; });
    if (!tabs_.empty() && (force || fileDirty_ || showingGitChanges)) {
        if (!IsWindowVisible(window_) && !viewer().hasDocument()) { fileDirty_ = true; return; }
        // F5 restarts diffs that are still loading; automatic refreshes let them land.
        if (force) for (auto& load : diffLoads_) load.cancel();
        saveTab(); loadGroups(true);
    }
    fileDirty_ = false;
}
void ProjectRuntime::Impl::watch() {
    if (root_.wsl()) return;
    watchDirectory_.reset(CreateFileW(root_.local().c_str(), FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr));
    watchEvent_.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!watchDirectory_ || !watchEvent_) { status(L"Folder watching unavailable; use F5 to refresh."); stopWatch(); return; }
    watchOperation_ = {}; watchOperation_.hEvent = watchEvent_.value; armWatch();
}
void ProjectRuntime::Impl::armWatch() {
    if (!watchDirectory_) return;
    ResetEvent(watchEvent_.value);
    watchPending_ = ReadDirectoryChangesW(watchDirectory_.value, watchBuffer_.data(), static_cast<DWORD>(watchBuffer_.size()), TRUE, FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME | FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_LAST_WRITE, nullptr, &watchOperation_, nullptr) != FALSE;
    if (!watchPending_) status(L"Folder watching unavailable; use F5 to refresh.");
}
void ProjectRuntime::Impl::pollWatch() {
    const auto now = GetTickCount64();
    if (root_.wsl() && provider_) {
        const auto usage = provider_->watchUsage();
        const bool usageChanged = !(usage == watchUsage_);
        if (usageChanged) { watchUsage_ = usage; statusDirty_ = true; }
        const auto changes = connected_ ? provider_->takeChanges() : ProviderChanges{};
        if (connected_ && provider_->state() != ConnectionState::Ready) { connected_ = false; ++generation_; for (auto& serial : serial_) ++serial; for (auto& view : viewers_) view.cancelFileWindowRequest(); connectionError_ = provider_->error(); status(L"WSL disconnected. " + connectionError_ + L" Your edits have been kept. Use F5 to reconnect."); if (owner_ && owner_->changed) owner_->changed(); }
        else if (connected_) {
            if (changes.watchLimited || (usageChanged && usage && usage->limited)) { watchLimited_ = true; status(watchLimitMessage(usage)); }
            if (changes.changed) {
                if (!dirty_) dirtySince_ = now;
                dirty_ = true; filesDirty_ |= changes.files; lastEvent_ = now;
                fileDirty_ |= changes.allContent;
                for (const auto& path : changes.contentPaths) for (const auto& tab : tabs_)
                    if (tab.displayed && (path.contains(tab.path) || path.contains(tab.comparePath))) fileDirty_ = true;
            }
        }
    }
    if (watchPending_ && WaitForSingleObject(watchEvent_.value, 0) == WAIT_OBJECT_0) {
        DWORD bytes = 0; const bool ok = GetOverlappedResult(watchDirectory_.value, &watchOperation_, &bytes, FALSE) != FALSE;
        bool relevant = !ok || !bytes;
        if (relevant) fileDirty_ = filesDirty_ = true;
        for (size_t offset = 0; ok && offset + sizeof(FILE_NOTIFY_INFORMATION) <= bytes;) {
            const auto info = reinterpret_cast<const FILE_NOTIFY_INFORMATION*>(watchBuffer_.data() + offset);
            const std::wstring name(info->FileName, info->FileNameLength / sizeof(wchar_t));
            const auto change = classifyFileChange(utf8(name), info->Action != FILE_ACTION_MODIFIED, true);
            relevant |= change.relevant; filesDirty_ |= change.files;
            if (change.content && !tabs_.empty()) {
                const auto changed = pathKey(root_ / name), selected = pathKey(selectedPath());
                if (changed == selected || selected.rfind(changed + L"\\", 0) == 0 || std::any_of(tabs_.begin(), tabs_.end(), [&](const Tab& tab) { return tab.displayed && (changed == pathKey(tab.path) || changed == pathKey(tab.comparePath)); })) fileDirty_ = true;
            }
            if (!info->NextEntryOffset) break;
            offset += info->NextEntryOffset;
        }
        if (relevant) { if (!dirty_) dirtySince_ = now; dirty_ = true; lastEvent_ = now; }
        watchPending_ = false; armWatch();
    }
    if (dirty_ && (now - lastEvent_ >= 500 || now - dirtySince_ >= 2000)) { dirty_ = false; refresh(false); }
    if (statusDirty_) { statusDirty_ = false; updateStatusBar(); }
}
void ProjectRuntime::Impl::stopWatch(ShutdownProgress* progress) {
    KillTimer(window_, timerId);
    if (watchDirectory_ && watchPending_) {
        const auto cancel = [this] { CancelIoEx(watchDirectory_.value, &watchOperation_); DWORD bytes = 0; GetOverlappedResult(watchDirectory_.value, &watchOperation_, &bytes, TRUE); };
        if (progress) progress->wait(cancel); else cancel();
    }
    watchDirectory_.reset(); watchEvent_.reset(); watchPending_ = dirty_ = fileDirty_ = filesDirty_ = false;
}
void ProjectRuntime::Impl::toggleTerminal() {
    endTabDrag();
    saveTab();
    if (!terminal_.dockCount()) {
        int group = focusedGroup_;
        if (!tabs_.empty()) {
            group = dock_.split(group, DockSide::Bottom);
            if (group < 0) { status(L"Cannot open terminal: too many tab groups."); return; }
            ensureGroup(group);
        }
        hiddenDockGroup_ = group; terminalVisible_ = true;
        terminal_.dockAdd(group, false, {});
        return;
    }
    const auto previous = dockGeometry_.panes;
    const int focused = focusedGroup_;
    terminalVisible_ = !terminalVisible_;
    if (terminalVisible_) {
        if (dock_.pane(hiddenDockGroup_)) focusedGroup_ = hiddenDockGroup_;
        else {
            const auto full = dock_.arrange({editorRect_.left, editorRect_.top, editorRect_.right, editorRect_.bottom}, splitter_);
            for (const auto& pane : full.panes) if (std::none_of(previous.begin(), previous.end(), [&](const DockPlacement& old) { return old.group == pane.group; })) { focusedGroup_ = pane.group; break; }
        }
    }
    layout(false);
    if (!terminalVisible_) {
        if (focused != focusedGroup_) hiddenDockGroup_ = focused;
        else for (const auto& pane : previous) if (std::none_of(dockGeometry_.panes.begin(), dockGeometry_.panes.end(), [&](const DockPlacement& current) { return current.group == pane.group; })) { hiddenDockGroup_ = pane.group; break; }
    }
    SetFocus(selectedWindow());
    if (owner_ && owner_->changed) owner_->changed();
}
LRESULT CALLBACK ProjectRuntime::Impl::procedure(HWND w, UINT m, WPARAM a, LPARAM b) {
    auto* self = reinterpret_cast<ProjectRuntime::Impl*>(GetWindowLongPtrW(w, GWLP_USERDATA));
    if (m == WM_NCCREATE) { self = static_cast<ProjectRuntime::Impl*>(reinterpret_cast<CREATESTRUCTW*>(b)->lpCreateParams); self->window_ = w; SetWindowLongPtrW(w, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self)); }
    return self ? self->handle(m, a, b) : DefWindowProcW(w, m, a, b);
}
LRESULT ProjectRuntime::Impl::handle(UINT m, WPARAM a, LPARAM b) {
    switch (m) {
    case WM_CREATE: create(); return 0;
    case WM_PAINT: paint(); return 0;
    case WM_ERASEBKGND: return 1;
    case WM_SIZE: layout(); return 0;
    case WM_GETMINMAXINFO: { auto info = reinterpret_cast<MINMAXINFO*>(b); info->ptMinTrackSize = {MulDiv(720, dpi_, 96), MulDiv(480, dpi_, 96)}; return 0; }
    case WM_DPICHANGED: { dpi(HIWORD(a)); const auto r = reinterpret_cast<RECT*>(b); SetWindowPos(window_, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE); return 0; }
    case wmWork: worker_->dispatch(); gitWorker_->dispatch(); diffWorker_->dispatch(); lineWorker_->dispatch(); spliceWorker_->dispatch(); return 0;
    case WM_TIMER: if (a == timerId) pollWatch(); else if (a == tabDragTimerId) scrollTabDrag(); return 0;
    case WM_APP + 15:
        if (!restoringProject_) { saveTab(); const bool changed = syncTerminalTabs(); if (changed) pruneGroups(); layout(false); if (changed) loadGroups(); }
        return 0;
    case WM_APP + 14: loadGroups(); return 0;
    case WM_APP + 13: if (!root_.empty()) { if (!watchDirectory_) watch(); refresh(); } return 0;
    case WM_APP + 12:
        if (!root_.empty() && IsWindowVisible(window_)) {
            pollWatch();
            if (!root_.wsl() || connected_) {
                for (int group = 0; group < groupCount(); ++group) if (groupTab(group) < tabs_.size() && !viewers_[group].hasDocument()) loadTab(true, group);
                if (watchLimited_) status(watchLimitMessage(watchUsage_));
            }
        }
        return 0;
    case WM_LBUTTONDOWN: {
        quickOpen_.close(); comparePicker_.close();
        const POINT point{GET_X_LPARAM(b), GET_Y_LPARAM(b)};
        const auto collapse = collapseButton();
        if (PtInRect(&collapse, point)) { collapseSidebar(); return 0; }
        const auto more = moreButton();
        if (PtInRect(&more, point)) { moreMenu(); return 0; }
        for (int group = 0; group < groupCount(); ++group) {
            const auto& pane = editorGroups_[group];
            if (PtInRect(&pane.add, point) || PtInRect(&pane.dropdown, point)) {
                focusedGroup_ = group;
                POINT screen{pane.dropdown.right, pane.dropdown.bottom}; ClientToScreen(window_, &screen);
                terminal_.dockAdd(group, PtInRect(&pane.dropdown, point) != FALSE, screen);
                return 0;
            }
        }
        if (std::any_of(editorGroups_.begin(), editorGroups_.end(), [&](const EditorGroup& pane) { return PtInRect(&pane.tabs, point) != FALSE; })) {
            if (selectDiffControl(point) || selectEditorMode(point)) return 0;
            const auto index = tabAt(point);
            if (index < tabs_.size()) {
                const auto rect = tabBounds(index);
                if (!tabs_[index].pinned && point.x >= rect.right - MulDiv(28, dpi_, 96)) closeTab(index);
                else {
                    selectTab(index); SetFocus(selectedWindow());
                    tabDrag_ = TabDrag{index, point, point, rect, false, std::nullopt};
                    SetCapture(window_);
                }
            } else for (auto& pane : editorGroups_) if (pane.overflow() && PtInRect(&pane.paging, point)) {
                const auto next = pane.pageButton(true);
                if (PtInRect(&next, point) && pane.firstRow + pane.rows < pane.starts.size()) ++pane.firstRow;
                else if (point.x < next.left && pane.firstRow) --pane.firstRow;
                layout(false);
            }
            return 0;
        }
        if (PtInRect(&sidebarSplitter_, point)) { dragging_ = 1; dragOffset_ = point.x - sidebarSplitter_.left; }
        else for (const auto& divider : dockGeometry_.dividers) {
            const RECT rect{divider.rect.left, divider.rect.top, divider.rect.right, divider.rect.bottom};
            if (PtInRect(&rect, point)) { dragging_ = 2; dockDragging_ = divider.node; break; }
        }
        if (dragging_) SetCapture(window_);
        return 0;
    }
    case WM_LBUTTONDBLCLK: {
        const POINT point{GET_X_LPARAM(b), GET_Y_LPARAM(b)};
        const auto collapse = collapseButton();
        if (PtInRect(&collapse, point)) { collapseSidebar(); return 0; }
        const auto more = moreButton();
        if (PtInRect(&more, point)) { moreMenu(); return 0; }
        if (selectDiffControl(point) || selectEditorMode(point)) return 0;
        const auto index = tabAt(point);
        if (index < tabs_.size()) {
            const auto rect = tabBounds(index);
            if (!tabs_[index].pinned && point.x >= rect.right - MulDiv(28, dpi_, 96)) return 0;
            selectTab(index); tabs_[index].preview = false; updateTabs(); SetFocus(selectedWindow());
            if (owner_ && owner_->changed) owner_->changed();
        }
        return 0;
    }
    // With CS_DBLCLKS, a rapid second press arrives as DBLCLK instead of DOWN.
    case WM_MBUTTONDOWN: case WM_MBUTTONDBLCLK: { closeTab(tabAt({GET_X_LPARAM(b), GET_Y_LPARAM(b)})); return 0; }
    case WM_CONTEXTMENU:
        if (reinterpret_cast<HWND>(a) == window_) { tabMenu({GET_X_LPARAM(b), GET_Y_LPARAM(b)}); return 0; }
        break;
    case WM_MOUSEMOVE: {
        const auto collapse = collapseButton();
        const bool hot = PtInRect(&collapse, {GET_X_LPARAM(b), GET_Y_LPARAM(b)}) != FALSE;
        if (hot != collapseHover_) { collapseHover_ = hot; InvalidateRect(window_, &collapse, FALSE); }
        const auto more = moreButton();
        const bool moreHot = PtInRect(&more, {GET_X_LPARAM(b), GET_Y_LPARAM(b)}) != FALSE;
        if (moreHot != moreHover_) { moreHover_ = moreHot; InvalidateRect(window_, &more, FALSE); }
        if (hot || moreHot) { TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, window_, 0}; TrackMouseEvent(&track); }
        if (tabDrag_) { updateTabDrag({GET_X_LPARAM(b), GET_Y_LPARAM(b)}); return 0; }
        if (dragging_) {
            RECT r{}; GetClientRect(window_, &r);
            if (dragging_ == 1) {
                const int boundary = GET_X_LPARAM(b) - dragOffset_;
                const int side = sidebarOnRight ? r.right - activityWidth_ - splitter_ - boundary : boundary - activityWidth_;
                sidebar_ = std::clamp(MulDiv(side, 96, dpi_), 130, std::max(130, MulDiv(r.right - activityWidth_ - splitter_, 96, dpi_) - 250));
            }
            else for (const auto& divider : dockGeometry_.dividers) if (divider.node == dockDragging_) {
                const int position = divider.horizontal ? GET_Y_LPARAM(b) - divider.area.top : GET_X_LPARAM(b) - divider.area.left;
                const int extent = divider.horizontal ? divider.area.bottom - divider.area.top : divider.area.right - divider.area.left;
                dock_.resize(divider.node, MulDiv(position, 1000, std::max(1, extent - splitter_)));
                break;
            }
            layout();
        } return 0;
    }
    // The More Actions menu commands can also be sent directly (used by GUI tests).
    case WM_COMMAND:
        if (LOWORD(a) == gitViewTreeCommand || LOWORD(a) == gitViewListCommand) { setGitView(LOWORD(a) == gitViewTreeCommand); return 0; }
        break;
    case WM_MOUSELEAVE:
        if (collapseHover_) { collapseHover_ = false; const auto collapse = collapseButton(); InvalidateRect(window_, &collapse, FALSE); }
        if (moreHover_) { moreHover_ = false; const auto more = moreButton(); InvalidateRect(window_, &more, FALSE); }
        return 0;
    case WM_LBUTTONUP:
        if (tabDrag_ && tabDrag_->active) updateTabDrag({GET_X_LPARAM(b), GET_Y_LPARAM(b)});
        endTabDrag(true);
        dragging_ = 0; if (GetCapture() == window_) ReleaseCapture(); return 0;
    case WM_CANCELMODE:
        endTabDrag(); dragging_ = 0; if (GetCapture() == window_) ReleaseCapture(); return 0;
    case WM_CAPTURECHANGED: endTabDrag(); dragging_ = 0; return 0;
    case WM_SETCURSOR:
        if (reinterpret_cast<HWND>(a) == window_ && LOWORD(b) == HTCLIENT) {
            if (tabDrag_) return TRUE;
            POINT p{}; GetCursorPos(&p); ScreenToClient(window_, &p);
            const auto collapse = collapseButton();
            const auto more = moreButton();
            if (PtInRect(&collapse, p) || PtInRect(&more, p)) { SetCursor(LoadCursorW(nullptr, IDC_HAND)); return TRUE; }
            for (const auto& pane : editorGroups_) if (PtInRect(&pane.tools, p)) { SetCursor(LoadCursorW(nullptr, IDC_HAND)); return TRUE; }
            if (PtInRect(&sidebarSplitter_, p)) { SetCursor(LoadCursorW(nullptr, IDC_SIZEWE)); return TRUE; }
            for (const auto& divider : dockGeometry_.dividers) {
                const RECT rect{divider.rect.left, divider.rect.top, divider.rect.right, divider.rect.bottom};
                if (PtInRect(&rect, p)) { SetCursor(LoadCursorW(nullptr, divider.horizontal ? IDC_SIZENS : IDC_SIZEWE)); return TRUE; }
            }
        }
        break;
    case WM_NOTIFY: {
        const auto header = reinterpret_cast<NMHDR*>(b);
        if (header->hwndFrom == tooltips_ && header->code == TTN_GETDISPINFOW && header->idFrom >= 100 && header->idFrom - 100 < tabTools_) {
            const size_t index = visibleTabs_[header->idFrom - 100];
            if (index < tabs_.size()) { tabTip_ = tabs_[index].terminalId.empty() ? tabs_[index].path.native() : titleFor(tabs_[index]); reinterpret_cast<NMTTDISPINFOW*>(b)->lpszText = tabTip_.data(); }
            return 0;
        }
        return 0;
    }
    case WM_CLOSE: return 0;
    case WM_DESTROY:
        if (fileDropTarget_) { RevokeDragDrop(window_); fileDropTarget_->Release(); fileDropTarget_ = nullptr; }
        KillTimer(window_, timerId); stopWatch(); quickOpen_.stop(); comparePicker_.stop(); searchPane_.stop(); if (gitWorker_) gitWorker_->stop(); if (diffWorker_) diffWorker_->stop(); if (lineWorker_) lineWorker_->stop(); stopExplorerHistory(); if (worker_) worker_->stop(); terminal_.stop(); explorer_.clear(); changes_.clear();
        return 0;
    default: break;
    }
    return DefWindowProcW(window_, m, a, b);
}
bool ProjectRuntime::Impl::key(const MSG& message) {
        if (message.message == WM_KEYDOWN && message.wParam == VK_ESCAPE && tabDrag_) { endTabDrag(); return true; }
        // Ctrl+J belongs to the shell; Ctrl+` can still toggle the lower pane.
        if (message.message == WM_KEYDOWN && (GetKeyState(VK_CONTROL) & 0x8000) &&
            !(GetKeyState(VK_SHIFT) & 0x8000) && !(GetKeyState(VK_MENU) & 0x8000) &&
            (message.wParam == VK_OEM_3 || (message.wParam == 'J' && !terminal_.contains(message.hwnd)))) { quickOpen_.close(); comparePicker_.close(); toggleTerminal(); return true; }
        if (terminal_.key(message)) return true;
        // Let every terminal session (and its rename input) receive its own keys,
        // except Ctrl+P (Quick Open) and Ctrl+Shift+F (SEARCH) which still work from a terminal.
        if (terminal_.contains(message.hwnd)) {
            if (message.message == WM_KEYDOWN && message.wParam == 'P' && (GetKeyState(VK_CONTROL) & 0x8000) &&
                !(GetKeyState(VK_SHIFT) & 0x8000) && !(GetKeyState(VK_MENU) & 0x8000)) { comparePicker_.close(); quickOpen_.show(); return true; }
            if (message.message == WM_KEYDOWN && message.wParam == 'F' && (GetKeyState(VK_CONTROL) & 0x8000) &&
                (GetKeyState(VK_SHIFT) & 0x8000) && !(GetKeyState(VK_MENU) & 0x8000)) { quickOpen_.close(); comparePicker_.close(); selectSidebar(Sidebar::Search); return true; }
            return false;
        }
        if (gitCommit_.contains(message.hwnd)) return gitCommit_.key(message);
        if (explorer_.dragging() && (message.message == WM_KEYDOWN || message.message == WM_CHAR)) {
            SendMessageW(tree_, message.message, message.wParam, message.lParam); return true;
        }
        const bool key = message.message == WM_KEYDOWN;
        const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
        const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        if (key && ctrl && !shift && !(GetKeyState(VK_MENU) & 0x8000) && message.wParam == 'N') { newFile(); return true; }
        if (key && ctrl && shift && !(GetKeyState(VK_MENU) & 0x8000) && message.wParam == 'F') {
            const auto seed = message.hwnd == viewer().window() || IsChild(viewer().window(), message.hwnd) ? viewer().searchSeed() : std::nullopt;
            quickOpen_.close(); selectSidebar(Sidebar::Search, false, seed); return true;
        }
        if (key && ctrl && !shift && !(GetKeyState(VK_MENU) & 0x8000) && message.wParam == 'P') { comparePicker_.close(); quickOpen_.show(); return true; }
        if (key && ctrl && shift && !(GetKeyState(VK_MENU) & 0x8000) && message.wParam == 'P') {
            comparePicker_.close();
            std::vector<QuickOpenItem> commands;
            if (activeTab_ < tabs_.size() && tabs_[activeTab_].terminalId.empty() && !tabs_[activeTab_].diff && tabs_[activeTab_].buffer)
                commands.push_back({"compare-active-file", L"Compare Active File With ...", tabs_[activeTab_].path.filename().native()});
            quickOpen_.showCommands(std::move(commands)); return true;
        }
        if (key && ctrl && message.wParam == 'O') { quickOpen_.close(); chooseFolder(); return true; }
        if ((quickOpen_.visible() || comparePicker_.visible()) && key) return false;
        const bool searchFocus = message.hwnd == searchPane_.window() || IsChild(searchPane_.window(), message.hwnd);
        if (searchFocus && key && !ctrl && message.wParam == VK_F5) {
            if (root_.wsl() && (!connected_ || provider_->state() != ConnectionState::Ready)) connectRemote(); else searchPane_.refresh();
            return true;
        }
        if (!searchFocus && GetFocus() != terminal_.window() && viewer().findKey(message)) return true;
        if (searchFocus && key && ctrl && !shift && message.wParam == 'F') { viewer().find(); return true; }
        if (searchFocus && key && !ctrl && message.wParam == VK_TAB) return false;
        if (key && !ctrl && IsChild(viewer().window(), message.hwnd) && message.wParam == VK_TAB) return false;
        if (key && ctrl && shift && message.wParam == 'E') { selectSidebar(Sidebar::Explorer); return true; }
        if (key && ctrl && shift && message.wParam == 'G') { selectSidebar(Sidebar::Git); return true; }
        if (key && ctrl && shift && message.wParam == 'B') { selectSidebar(Sidebar::Git); return true; }
        if (key && ctrl && message.wParam == VK_TAB && !tabs_.empty()) { selectTab(activeTab_ >= tabs_.size() ? 0 : (activeTab_ + (shift ? tabs_.size() - 1 : 1)) % tabs_.size()); SetFocus(selectedWindow()); return true; }
        if (key && ctrl && message.wParam == 'W' && GetFocus() != terminal_.window()) { closeTab(activeTab_); return true; }
        if (key && message.wParam == VK_F5 && GetFocus() != terminal_.window()) { refresh(); if (sidebarVisible_ && activeSidebar_ == Sidebar::Search) searchPane_.refresh(); return true; }
        if (key && message.wParam == VK_F6 && GetFocus() != terminal_.window()) { showDiff(); return true; }
        if (key && message.wParam == VK_F7 && GetFocus() != terminal_.window()) { const bool inlineView = !viewer().diffInline(); for (auto& view : viewers_) view.setDiffLayout(inlineView); return true; }
        if (key && message.wParam == VK_TAB && GetFocus() != terminal_.window() && std::none_of(viewers_.begin(), viewers_.end(), [](const Viewer& view) { return GetFocus() == view.window(); })) {
            const HWND files = !sidebarVisible_ ? explorerButton_ : activeSidebar_ == Sidebar::Search ? searchPane_.window() : explorerSidebar() ? (IsWindowVisible(tree_) ? tree_ : activeSidebar_ == Sidebar::Context ? contextButton() : explorerButton_) : (IsWindowVisible(gitTree_) ? gitTree_ : gitButton());
            SetFocus(GetFocus() == files ? viewer().window() : terminalVisible_ ? terminal_.window() : files); return true;
        }

    return false;
}
ProjectRuntime::ProjectRuntime(StatusBar& statusBar) : impl_(std::make_unique<Impl>(statusBar)) { impl_->owner_ = this; }
ProjectRuntime::~ProjectRuntime() {
    shutdown();
    if (impl_->window_ && IsWindow(impl_->window_)) DestroyWindow(impl_->window_);
}
void ProjectRuntime::create(HWND parent, HINSTANCE instance, AiEventQueue* hooks) {
    impl_->instance_ = instance;
    WNDCLASSW cls{}; cls.style = CS_DBLCLKS; cls.lpfnWndProc = Impl::procedure; cls.hInstance = instance; cls.lpszClassName = L"PoppyProject"; cls.hCursor = LoadCursorW(nullptr, IDC_ARROW); RegisterClassW(&cls);
    impl_->window_ = CreateWindowExW(0, cls.lpszClassName, L"Project", WS_CHILD | WS_CLIPCHILDREN | WS_CLIPSIBLINGS, 0, 0, 0, 0, parent, nullptr, instance, impl_.get());
    impl_->terminal_.connect(hooks);
}
void ProjectRuntime::shutdown(ShutdownProgress* progress, bool preserveTerminals) {
    if (progress) progress->detail(L"Stopping file watchers and search tasks…");
    impl_->stopWatch(progress); impl_->quickOpen_.stop(progress); impl_->comparePicker_.stop(progress); impl_->searchPane_.stop(progress);
    if (progress) progress->detail(L"Stopping Git tasks…");
    if (impl_->gitWorker_) {
        if (progress) progress->wait([this] { impl_->gitWorker_->stop(); }); else impl_->gitWorker_->stop();
    }
    if (impl_->diffWorker_) {
        if (progress) progress->wait([this] { impl_->diffWorker_->stop(); }); else impl_->diffWorker_->stop();
    }
    if (impl_->lineWorker_) {
        if (progress) progress->wait([this] { impl_->lineWorker_->stop(); }); else impl_->lineWorker_->stop();
    }
    if (impl_->spliceWorker_) {
        if (progress) progress->detail(L"Finishing large file saves…");
        if (progress) progress->wait([this] { impl_->spliceWorker_->drain(); impl_->spliceWorker_->stop(); }); else { impl_->spliceWorker_->drain(); impl_->spliceWorker_->stop(); }
    }
    if (progress) progress->detail(L"Cleaning up file operation history…");
    impl_->stopExplorerHistory(progress);
    if (impl_->worker_) {
        if (progress) progress->wait([this] { impl_->worker_->stop(); }); else impl_->worker_->stop();
    }
    if (preserveTerminals) impl_->terminal_.detach(progress); else impl_->terminal_.stop(progress);
}
void ProjectRuntime::disconnect(ShutdownProgress* progress) {
    if (!impl_->provider_) return;
    if (progress) progress->wait([this] { impl_->provider_->disconnect(); }); else impl_->provider_->disconnect();
}
bool ProjectRuntime::canClose() {
    if (impl_->gitDiscardPending_ || impl_->gitStashPending_ || impl_->gitCommitPending_) { impl_->gitWorker_->drain(); impl_->gitWorker_->dispatch(); if (impl_->gitDiscardPending_ || impl_->gitStashPending_ || impl_->gitCommitPending_) return false; }
    if (impl_->renamePending_ || impl_->pastePending_ || impl_->createPending_) { impl_->worker_->drain(); impl_->worker_->dispatch(); }
    impl_->saveTab(); std::set<const EditBuffer*> confirmed;
    for (size_t i = 0; i < impl_->tabs_.size(); ++i)
        if ((!impl_->tabs_[i].buffer || confirmed.insert(impl_->tabs_[i].buffer.get()).second) && !impl_->confirmTab(i)) return false;
    return true;
}
void ProjectRuntime::revalidate() { PostMessageW(window(), WM_APP+13, 0, 0); }
bool ProjectRuntime::checkRoot(std::function<void(std::optional<bool>)> done) {
    auto& impl = *impl_;
    if (!impl.root_.wsl() || !impl.provider_ || impl.connecting_ || !impl.connected_ || impl.rootChecking_ || impl.provider_->state() != ConnectionState::Ready) return false;
    impl.rootChecking_ = true;
    const auto root = impl.root_; const auto provider = impl.provider_; const bool missing = impl.rootMissing_; const auto generation = impl.generation_;
    impl.worker_->submit(L"stat-root", [&impl, root, provider, missing, generation, done = std::move(done)] {
        auto exists = provider->directoryExists(root);
        // inotify dropped the watch with the deleted folder. Connecting again
        // watches the recreated folder.
        if (exists && *exists && missing) { try { provider->connect(root); } catch (const std::exception&) { exists.reset(); } }
        impl.worker_->complete([&impl, generation, exists, done] {
            impl.rootChecking_ = false;
            if (generation == impl.generation_ && exists) impl.rootMissing_ = !*exists;
            done(generation == impl.generation_ ? exists : std::nullopt);
        });
    });
    return true;
}
void ProjectRuntime::initialize(const ResourceId& path, const ProjectSession& state, bool saved) { if (saved) impl_->initialState_ = state; impl_->openFolder(path); }
void ProjectRuntime::rememberFocus() {
    // Only a control inside this project can be restored; keep the last one otherwise.
    const HWND focus = GetFocus();
    if (!focus || !IsChild(window(), focus)) return;
    impl_->lastFocus_ = focus;
    if (impl_->terminal_.contains(focus)) impl_->focusedPane_ = "terminal";
    else if (focus == impl_->tree_) impl_->focusedPane_ = "explorer";
    else if (focus == impl_->gitTree_) impl_->focusedPane_ = "git";
    else if (focus == impl_->viewer().window() || IsChild(impl_->viewer().window(), focus)) impl_->focusedPane_ = "viewer";
}
void ProjectRuntime::activate(bool active) {
    impl_->active_ = active;
    impl_->searchPane_.active(active && impl_->sidebarVisible_ && impl_->activeSidebar_ == Sidebar::Search);
    if (active && impl_->root_.wsl() && !impl_->connected_ && impl_->provider_ && impl_->provider_->state() == ConnectionState::Disconnected) impl_->connectRemote();
    if (!active) {
        impl_->saveTab(); rememberFocus();
        impl_->quickOpen_.close(false); impl_->comparePicker_.close(false); impl_->endTabDrag(); ShowWindow(window(), SW_HIDE);
    }
    else {
        ShowWindow(window(), SW_SHOWNA); impl_->layout(false);
        impl_->updateStatusBar();
        HWND focus = impl_->lastFocus_;
        if (!focus || !IsWindow(focus) || !IsWindowVisible(focus)) {
            focus = impl_->focusedPane_ == "terminal" && impl_->terminalVisible_ && impl_->terminal_.dockCount() ? impl_->terminal_.window() : impl_->focusedPane_ == "explorer" && IsWindowVisible(impl_->tree_) ? impl_->tree_ : impl_->focusedPane_ == "git" && IsWindowVisible(impl_->gitTree_) ? impl_->gitTree_ : impl_->selectedWindow();
        }
        SetFocus(focus); impl_->terminal_.acknowledge(); PostMessageW(window(), WM_APP+12, 0, 0);
        if (!impl_->restoringProject_ && focus && focus == impl_->terminal_.window() && activated)
            activated({0, {}, impl_->terminal_.activeSessionId()});
        else if (focus == impl_->viewer().window() || IsChild(impl_->viewer().window(), focus)) impl_->recordEditorNavigation();
    }
}
void ProjectRuntime::setDpi(UINT dpi) { impl_->dpi(dpi); }
void ProjectRuntime::poll() { if (ready()) impl_->pollWatch(); impl_->terminal_.pollNotifications(); impl_->terminal_.acknowledge(); }
bool ProjectRuntime::animateAiStatus(bool present) { return impl_->terminal_.animateAiStatus(present); }
bool ProjectRuntime::key(const MSG& message) { return impl_->key(message); }
bool ProjectRuntime::terminalInput(HWND window) const { return impl_->terminal_.contains(window); }
ProjectSession ProjectRuntime::snapshot() { return impl_->saveSession(); }
AiSummary ProjectRuntime::summary() const { return impl_->terminal_.summary(); }
size_t ProjectRuntime::gitChanges() const { return impl_->gitChanges_; }
std::wstring ProjectRuntime::description() const { return (impl_->root_.wsl() ? L"\n" + (impl_->connectionError_.empty() ? impl_->provider_->error() : impl_->connectionError_) + (impl_->watchLimited_ ? L"\n" + watchLimitMessage(impl_->watchUsage_) : L"") : L"") + impl_->terminal_.description(); }
bool ProjectRuntime::apply(const AiEvent& event) { return impl_->terminal_.apply(event); }
void ProjectRuntime::focusAttention() { impl_->terminalVisible_ = true; impl_->layout(false); impl_->terminal_.focusAttention(); }
bool ProjectRuntime::canNavigate(const NavigationTarget& target) const {
    return ready() && (target.editor ? !target.editor->closed : impl_->terminal_.hasSession(target.terminal));
}
void ProjectRuntime::navigate(const NavigationTarget& target) {
    if (!canNavigate(target)) return;
    if (!target.editor) {
        impl_->terminalVisible_ = true; impl_->layout(false); impl_->terminal_.activateSession(target.terminal); return;
    }
    impl_->saveTab();
    auto found = std::find_if(impl_->tabs_.begin(), impl_->tabs_.end(), [&](const Tab& tab) {
        return tab.navigation == target.editor || sameEditorTab(tab, target.editor->tab);
    });
    size_t index = static_cast<size_t>(found - impl_->tabs_.begin());
    if (found == impl_->tabs_.end()) {
        auto tab = target.editor->tab; tab.navigation = target.editor;
        // A previously split group may have disappeared while this preview was hidden.
        if (!impl_->dock_.pane(tab.group)) index = openEditorFilePreview(impl_->tabs_, std::move(tab), impl_->dock_, impl_->focusedGroup_);
        else index = openEditorPreview(impl_->tabs_, std::move(tab));
        if (index >= impl_->tabs_.size()) { impl_->status(L"Cannot open file: too many tab groups."); return; }
        impl_->tabs_[index].navigation = target.editor;
        // The replacement can occupy the active index, but needs a fresh document.
        impl_->focusedGroup_ = impl_->tabs_[index].group;
        for (auto& current : impl_->tabs_) if (current.group == impl_->focusedGroup_) current.displayed = false;
        impl_->tabs_[index].displayed = true; impl_->activeTab_ = index;
        impl_->layout(); impl_->loadTab();
    } else impl_->selectTab(index);
    SetFocus(impl_->selectedWindow());
}
size_t ProjectRuntime::documentBytes() const {
    if (std::any_of(impl_->tabs_.begin(), impl_->tabs_.end(), [](const Tab& tab) { return tab.buffer && (tab.buffer->dirty() || tab.buffer->saving); })) return 0;
    size_t bytes = 0; for (const auto& view : impl_->viewers_) bytes += view.documentBytes();
    for (const auto& tab : impl_->tabs_) if (tab.buffer && std::none_of(impl_->viewers_.begin(), impl_->viewers_.end(), [&](const Viewer& view) { return view.buffer() == tab.buffer; })) bytes += tab.buffer->document.text.capacity() + tab.buffer->baseline.capacity();
    return bytes;
}
void ProjectRuntime::releaseDocument() {
    impl_->saveTab(); if (std::any_of(impl_->tabs_.begin(), impl_->tabs_.end(), [](const Tab& tab) { return tab.buffer && (tab.buffer->dirty() || tab.buffer->saving); })) return;
    for (auto& tab : impl_->tabs_) { tab.buffer.reset(); tab.diffBefore.reset(); }
    for (int group = 0; group < impl_->groupCount(); ++group) { ++impl_->serial_[group]; impl_->waitingForGit_[group] = false; impl_->viewers_[group].message(L""); }
}
HWND ProjectRuntime::window() const { return impl_->window_; }
bool ProjectRuntime::ready() const { return !impl_->root_.empty(); }
bool ProjectRuntime::hasUnsaved() const { return impl_->renamePending_ || impl_->pastePending_ || impl_->createPending_ || std::any_of(impl_->tabs_.begin(), impl_->tabs_.end(), [](const Tab& tab) { return tab.buffer && (tab.buffer->dirty() || tab.buffer->saving); }); }
std::wstring ProjectRuntime::connectionDescription() const {
    if (!impl_->root_.wsl()) return {};
    return impl_->connecting_ ? L"Connecting" : impl_->connected_ && impl_->provider_->state() == ConnectionState::Ready ? L"Connected" : impl_->connectionError_.empty() && impl_->provider_->error().empty() ? L"Disconnected" : L"Unavailable";
}

}
