#include "wsl_protocol.h"
#include "git_history.h"
#include "git_ignore.h"
#include "content_search_protocol.h"
#include "wsl_bootstrap.h"
#include "explorer_history.h"
#include "explorer_clipboard_paths.h"
#include "text.h"
#include "file_tail.h"
#include "terminal_model.h"
#include <algorithm>
#include <chrono>
#include <cerrno>
#include <csignal>
#include <deque>
#include <filesystem>
#include <fstream>
#include <fcntl.h>
#include <iostream>
#include <poll.h>
#include <set>
#include <stdexcept>
#include <system_error>
#include <sys/stat.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <thread>
#include <unistd.h>

namespace fs = std::filesystem;
using namespace poppy::wsl;
namespace {
void check(bool value, const char* message) { if (!value) throw std::runtime_error(message); }
struct Fixture {
    fs::path root;
    Fixture() { std::string name = (fs::current_path()/"Poppy WSL 日本語 ' $ XXXXXX").string(); const auto created = mkdtemp(name.data()); check(created != nullptr,"Cannot create helper fixture in the build directory"); root = created; }
    ~Fixture() { std::error_code error; fs::remove_all(root, error); }
};
void write(const fs::path& path, const std::string& bytes) {
    std::ofstream file(path, std::ios::binary);
    if (!file) throw std::system_error(errno, std::generic_category(), "Cannot open fixture: " + path.string());
    file.write(bytes.data(), static_cast<std::streamsize>(bytes.size())); file.close();
    if (!file) throw std::system_error(errno ? errno : EIO, std::generic_category(), "Cannot write fixture: " + path.string());
}
std::string disk(const fs::path& path) { std::ifstream file(path, std::ios::binary); return std::string(std::istreambuf_iterator<char>(file), {}); }
struct Result { Message metadata; std::vector<Message> entries; std::string bytes; bool last = false; };
class Helper {
public:
    explicit Helper(const std::string& executable, const fs::path& bootstrapHome = {}) {
        const std::string binary = bootstrapHome.empty() ? "" : disk(executable), hash = sha256(binary), size = std::to_string(binary.size());
        int toChild[2], fromChild[2]; check(!pipe(toChild) && !pipe(fromChild),"Cannot create test pipes");
        child_ = fork(); check(child_ >= 0,"Cannot start test helper");
        if (!child_) { dup2(toChild[0],0); dup2(fromChild[1],1); close(toChild[0]); close(toChild[1]); close(fromChild[0]); close(fromChild[1]); if (!bootstrapHome.empty()) { setenv("HOME",bootstrapHome.c_str(),1); execl("/bin/sh","/bin/sh","-c",bootstrap,"poppy-bootstrap",helperVersion,hash.c_str(),size.c_str(),nullptr); } else execl(executable.c_str(),executable.c_str(),"--stdio",nullptr); _exit(127); }
        input_ = toChild[1]; output_ = fromChild[0]; close(toChild[0]); close(fromChild[1]);
        if (!binary.empty()) raw(binary);
    }
    ~Helper() { if (input_ >= 0) close(input_); if (output_ >= 0) close(output_); if (child_ > 0) { int status; if (!waitpid(child_, &status, WNOHANG)) { kill(child_, SIGKILL); waitpid(child_,&status,0); } } }
    void frame(const Frame& frame) { raw(encodeFrame(frame)); }
    void raw(const std::string& bytes) { size_t at = 0; while (at < bytes.size()) { const auto count = ::write(input_,bytes.data()+at,bytes.size()-at); check(count > 0,"Helper input disconnected"); at += static_cast<size_t>(count); } }
    uint64_t request(Message m, const std::string* bytes = nullptr) {
        const auto id = next_++; m["id"] = std::to_string(id); m["projectId"] = "fixture"; m["generation"] = "7"; frame({1,encodeMessage(m)});
        if (bytes) { size_t at = 0; do { const size_t count = std::min(maxChunk, bytes->size()-at); frame(dataFrame(id,at,at+count == bytes->size(),std::string_view(*bytes).substr(at,count))); at += count; } while (at < bytes->size()); }
        return id;
    }
    Result wait(uint64_t id, bool success = true) {
        Result result; const auto deadline = std::chrono::steady_clock::now()+std::chrono::seconds(12);
        for (;;) {
            Frame frame;
            const auto pending = std::find_if(deferred_.begin(), deferred_.end(), [id](const Frame& f) { return f.kind == 1 ? number(decodeMessage(f.payload),"id") == id : decodeChunk(f).id == id; });
            if (pending != deferred_.end()) { frame = std::move(*pending); deferred_.erase(pending); } else frame = next(deadline);
            if (frame.kind == 1) {
                auto message = decodeMessage(frame.payload);
                if (field(message, "event") == "watchUsage") { watchUsage_ = std::move(message); ++usageEvents_; continue; }
                if (!field(message,"event").empty()) { events_.push_back(std::move(message)); continue; }
                if (number(message,"id") != id) { deferred_.push_back(std::move(frame)); continue; }
                check(field(message,"projectId") == "fixture" && field(message,"generation") == "7","Helper response crossed projects/generations");
                if (field(message,"entry") == "1") result.entries.push_back(std::move(message));
                else { for (const auto& item : message) result.metadata[item.first] = item.second; if (field(message,"done") == "1") { if (success) check(field(message,"error").empty(),field(message,"error").c_str()); else check(!field(message,"error").empty(),"Expected operation to fail"); return result; } }
            } else {
                const auto chunk = decodeChunk(frame); if (chunk.id != id) { deferred_.push_back(std::move(frame)); continue; }
                check(!result.last && chunk.offset == result.bytes.size(),"Body chunks are out of order"); result.bytes += chunk.bytes; result.last = chunk.last;
            }
        }
    }
    Result call(const std::string& op, const fs::path& path, Message extra = {}, const std::string* bytes = nullptr, bool success = true) { extra["op"] = op; extra["path"] = path.string(); return wait(request(std::move(extra),bytes), success); }
    void hello() { check(field(wait(request({{"op","hello"},{"protocolVersion","1"}})).metadata,"architecture") == "x86_64","Unexpected helper architecture"); }
    bool event() {
        for (const auto& event : events_) if (field(event, "event") == "rescanRequired") return true;
        const auto deadline = std::chrono::steady_clock::now()+std::chrono::seconds(3);
        while (std::chrono::steady_clock::now() < deadline) { auto f = next(deadline); if (f.kind == 1 && field(decodeMessage(f.payload),"event") == "rescanRequired") return true; }
        return false;
    }
    std::vector<Message> takeEvents(std::chrono::milliseconds duration) {
        auto result = std::exchange(events_, {});
        const auto deadline = std::chrono::steady_clock::now() + duration;
        for (;;) {
            while (!frames_.empty()) {
                auto frame = std::move(frames_.front()); frames_.pop_front();
                if (frame.kind == 1) {
                    auto message = decodeMessage(frame.payload);
                    if (field(message, "event") == "watchUsage") { watchUsage_ = std::move(message); ++usageEvents_; continue; }
                    if (!field(message, "event").empty()) { result.push_back(std::move(message)); continue; }
                }
                deferred_.push_back(std::move(frame));
            }
            const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
            if (remaining <= 0) return result;
            pollfd fd{output_, POLLIN, 0}; check(poll(&fd, 1, static_cast<int>(std::min<int64_t>(remaining, 100))) >= 0, "Cannot poll helper events");
            if (fd.revents & (POLLIN | POLLHUP)) {
                char bytes[65536]; const auto count = ::read(output_, bytes, sizeof(bytes)); check(count > 0, "Helper disconnected while watching");
                reader_.feed(std::string_view(bytes, static_cast<size_t>(count)), [&](Frame frame) { frames_.push_back(std::move(frame)); });
            }
        }
    }
    const Message& watchUsage() const { return watchUsage_; }
    size_t usageEvents() const { return usageEvents_; }
    void eof() {
        close(input_); input_ = -1; const auto deadline = std::chrono::steady_clock::now()+std::chrono::seconds(3); int status = 0;
        while (waitpid(child_,&status,WNOHANG) == 0 && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        check(waitpid(child_,&status,WNOHANG) == -1,"Helper did not shut down after EOF"); child_ = -1;
    }
private:
    Frame next(std::chrono::steady_clock::time_point deadline) {
        // Defer responses for other requests until the current request completes.
        if (!frames_.empty()) { auto frame = std::move(frames_.front()); frames_.pop_front(); return frame; }
        if (std::chrono::steady_clock::now() >= deadline) throw std::runtime_error("Helper response timed out");
        pollfd fd{output_,POLLIN,0}; check(poll(&fd,1,1000) >= 0,"Cannot poll helper");
        if (fd.revents & (POLLIN|POLLHUP)) { char bytes[65536]; const auto count = ::read(output_,bytes,sizeof(bytes)); check(count > 0,"Helper output disconnected"); reader_.feed(std::string_view(bytes,static_cast<size_t>(count)),[&](Frame f){ frames_.push_back(std::move(f)); }); }
        return next(deadline);
    }
    pid_t child_ = -1; int input_ = -1, output_ = -1; uint64_t next_ = 1;
    FrameReader reader_; std::deque<Frame> frames_, deferred_; std::vector<Message> events_;
    Message watchUsage_; size_t usageEvents_ = 0;
};
std::string version(const Result& result) { return field(result.metadata,"version"); }
// A window's version names the file it was read from, never its content.
bool windowVersion(const Result& result) { return version(result).rfind("window:", 0) == 0; }
void watching(const std::string& executable) {
    using namespace std::chrono_literals;
    Fixture fixture; const auto project = fixture.root / "nested", git = project / ".git";
    fs::create_directories(git / "refs" / "heads"); fs::create_directory(git / "objects");
    const auto file = project / "file.txt"; write(file, "original");
    Helper helper(executable); helper.hello(); helper.call("connect", fixture.root);
    helper.call("gitRepositories", fixture.root); helper.call("indexFiles", fixture.root);
    helper.takeEvents(200ms);
    helper.call("listDirectory", project); helper.call("indexFiles", fixture.root);
    helper.call("gitRepositories", fixture.root); helper.call("readFile", file);
    check(helper.takeEvents(200ms).empty(), "Read-only operations generated change notifications");
    write(git / "index.lock", "lock"); fs::remove(git / "index.lock");
    write(git / "FETCH_HEAD", "fetch"); write(git / "objects" / "temporary", "object");
    write(git / "refs" / "heads" / "main.lock", "lock"); fs::remove(git / "refs" / "heads" / "main.lock");
    check(helper.takeEvents(200ms).empty(), "Git bookkeeping caused a refresh loop");
    write(git / "index", "index");
    auto events = helper.takeEvents(300ms); check(!events.empty(), "Git index update was lost");
    for (const auto& event : events) check(field(event, "path") == project.string() && field(event, "files") == "0" && field(event, "content") == "0", "Git update invalidated file lists or documents");
    write(file, "edited"); events = helper.takeEvents(300ms); check(!events.empty(), "Content update was lost");
    for (const auto& event : events) check(field(event, "path") == file.string() && field(event, "files") == "0" && field(event, "content") == "1", "Content update requested a new file index");
    const auto added = project / "added.txt"; write(added, "new"); events = helper.takeEvents(300ms);
    check(std::any_of(events.begin(), events.end(), [&](const Message& event) { return field(event, "path") == added.string() && field(event, "files") == "1"; }), "An added file did not invalidate the index");
    // A worktree's Git directory may be outside the worktree and lack a .git
    // component. Notify its owning worktree, including shared Git directories.
    const auto worktree = fixture.root / "worktree", metadata = fixture.root / "metadata";
    fs::create_directory(worktree); fs::create_directories(metadata / "refs" / "heads");
    write(worktree / ".git", "gitdir: " + metadata.string() + '\n');
    helper.call("gitRepositories", fixture.root); helper.takeEvents(200ms);
    write(metadata / "index.lock", "lock"); fs::remove(metadata / "index.lock");
    check(helper.takeEvents(200ms).empty(), "External worktree locks triggered a refresh");
    write(metadata / "index", "index"); events = helper.takeEvents(300ms);
    check(std::any_of(events.begin(), events.end(), [&](const Message& event) { return field(event, "path") == worktree.string() && field(event, "files") == "0" && field(event, "content") == "0"; }), "An external Git directory did not notify its worktree");
    Fixture external;
    write(external.root / "target", "target"); fs::create_symlink(external.root / "target", project / "link.txt");
    helper.call("readFile", project / "link.txt"); helper.takeEvents(200ms);
    write(external.root / "target", "edited target"); events = helper.takeEvents(300ms);
    check(std::any_of(events.begin(), events.end(), [&](const Message& event) { return field(event, "path") == (project / "link.txt").string() && field(event, "content") == "1"; }), "A symlink target update did not notify the opened logical path");
    helper.eof();
}
void missingWatchDirectories(const std::string& executable) {
    using namespace std::chrono_literals;
    Fixture fixture;
    const auto project = fixture.root / "project", other = fixture.root / "other";
    fs::create_directory(project); fs::create_directory(other);
    write(project / "file.txt", "original");
    // A stale Explorer request or an incomplete .git pointer must fail only
    // that operation, rather than mark the entire shared connection limited.
    const auto removedMetadata = fs::path("/mnt") / fixture.root.filename() / "removed-metadata";
    write(project / ".git", "gitdir: " + removedMetadata.string() + '\n');
    Helper helper(executable); helper.hello();
    helper.call("connect", project); helper.call("connect", other);
    helper.call("indexFiles", project);
    helper.call("listDirectory", project / "removed", {}, nullptr, false);
    helper.call("listDirectory", project / "file.txt", {}, nullptr, false);
    helper.call("indexFiles", other);
    auto events = helper.takeEvents(400ms);
    check(field(helper.watchUsage(), "limited") == "0" && field(helper.watchUsage(), "reason").empty(), "Missing or non-directory paths left a shared watch warning");
    check(std::none_of(events.begin(), events.end(), [](const Message& event) { return field(event, "event") == "watchLimited"; }), "A stale path emitted a watch-limit notification");
    const auto added = other / "added.txt"; write(added, "new");
    events = helper.takeEvents(300ms);
    check(std::any_of(events.begin(), events.end(), [&](const Message& event) { return field(event, "path") == added.string() && field(event, "files") == "1"; }), "A stale path stopped another project's watch notifications");
    helper.eof();
}
void watchFailureDetails(const std::string& executable) {
    using namespace std::chrono_literals;
    Fixture fixture;
    const auto loop = fixture.root / "loop", target = loop / "metadata";
    fs::create_symlink("loop", loop);
    write(fixture.root / ".git", "gitdir: " + target.string() + '\n');
    Helper helper(executable); helper.hello(); helper.call("connect", fixture.root);
    helper.call("indexFiles", fixture.root);
    const auto events = helper.takeEvents(400ms);
    check(field(helper.watchUsage(), "limited") == "1" && field(helper.watchUsage(), "reason") == "watchFailed", "A real watch failure was hidden below the directory budget");
    check(field(helper.watchUsage(), "failedPath") == target.string() && !field(helper.watchUsage(), "watchError").empty(), "Watch failure omitted the failing directory or Linux error");
    check(std::any_of(events.begin(), events.end(), [](const Message& event) { return field(event, "event") == "watchLimited"; }), "A real watch failure did not notify the client");
    // A path can fit in an input frame but overflow a larger diagnostic frame
    // when JSON escaping is included. The failed operation must stay local.
    helper.call("listDirectory", fixture.root / std::string(32600, '\\'), {}, nullptr, false);
    helper.takeEvents(400ms);
    check(field(helper.watchUsage(), "failedPath") == "[path exceeds 4096 bytes]", "An oversized diagnostic path was not bounded");
    check(helper.call("readFile", fixture.root / ".git").bytes == disk(fixture.root / ".git"), "Watch diagnostics disconnected the shared helper");
    helper.eof();
}
void watchLimitIdle(const std::string& executable) {
    using namespace std::chrono_literals;
    uint64_t systemLimit = 0;
    check(static_cast<bool>(std::ifstream("/proc/sys/fs/inotify/max_user_watches") >> systemLimit) && systemLimit >= 8, "Cannot read a usable Linux watch quota for the integration test");
    const auto watchLimit = systemLimit / 2;
    Fixture fixture;
    const auto first = fixture.root / "first", second = fixture.root / "second";
    fs::create_directory(first); fs::create_directory(second);
    // Each scan stays below the 100,000-directory index limit. Verify shared
    // accounting beyond the old 65,536 cap without allocating half a large
    // host quota just for a test. Small quotas also exercise partial watching.
    const auto directoryCount = static_cast<size_t>(std::min<uint64_t>(watchLimit, 65536 + 16));
    const auto firstCount = directoryCount / 2;
    for (size_t i = 0; i < directoryCount; ++i)
        fs::create_directory((i < firstCount ? first : second) / ("directory-" + std::to_string(i)));
    write(fixture.root / "file", "readable");
    Helper helper(executable); helper.hello(); helper.call("connect", fixture.root); helper.call("indexFiles", first);
    check(helper.takeEvents(400ms).empty(), "A workspace below the dynamic watch budget reached the watch limit");
    check(number(helper.watchUsage(), "count") == firstCount + 2 && number(helper.watchUsage(), "limit") == watchLimit && number(helper.watchUsage(), "systemLimit") == systemLimit && field(helper.watchUsage(), "limited") == "0", "Watch progress did not report half the startup quota and the real shared count");
    const auto changed = first / ("directory-" + std::to_string(firstCount - 1)) / "added.txt"; write(changed, "new file");
    const auto updates = helper.takeEvents(300ms);
    check(std::any_of(updates.begin(), updates.end(), [&](const Message& event) { return field(event, "path") == changed.string() && field(event, "files") == "1"; }), "A large workspace lost directory change notifications");
    helper.call("indexFiles", second);
    const auto events = helper.takeEvents(2300ms);
    const bool limited = directoryCount + 3 > watchLimit;
    check(number(helper.watchUsage(), "count") == std::min<uint64_t>(directoryCount + 3, watchLimit) && number(helper.watchUsage(), "limit") == watchLimit && field(helper.watchUsage(), "limited") == (limited ? "1" : "0") && field(helper.watchUsage(), "reason") == (limited ? "poppyLimit" : ""), "Watch status did not enforce the shared dynamic budget");
    const auto notifications = helper.usageEvents(); helper.takeEvents(400ms);
    check(helper.usageEvents() == notifications, "Watch status was retransmitted while idle");
    check(std::count_if(events.begin(), events.end(), [](const Message& event) { return field(event, "event") == "watchLimited"; }) == (limited ? 1 : 0), "Unexpected watch-limit notification count");
    check(std::none_of(events.begin(), events.end(), [](const Message& event) { return field(event, "event") == "rescanRequired"; }), "An unchanged workspace rescanned periodically after reaching the watch limit");
    check(helper.call("readFile", fixture.root / "file").bytes == "readable", "Watch limit disconnected the project");
    helper.eof();
}
void creation(const std::string& executable) {
    Fixture fixture; Helper helper(executable); helper.hello(); helper.call("connect", fixture.root);
    const auto folder = fixture.root / "新規 フォルダー", file = folder / "空のファイル.txt";
    const std::string empty, replacement = "must not overwrite";
    check(field(helper.call("createDirectory", folder).metadata, "created") == "1", "New folder did not report creation");
    check(fs::is_directory(folder) && fs::is_empty(folder), "New folder was not empty or used the wrong path");
    helper.call("createFile", file, {{"size", "0"}}, &empty);
    check(fs::is_regular_file(file) && fs::file_size(file) == 0, "New text file was not empty");
    write(file, "keep existing content");
    helper.call("createFile", file, {{"size", std::to_string(replacement.size())}}, &replacement, false);
    helper.call("createDirectory", file, {}, nullptr, false);
    helper.call("createDirectory", folder, {}, nullptr, false);
    helper.call("createFile", folder, {{"size", "0"}}, &empty, false);
    check(disk(file) == "keep existing content", "File/folder collision overwrote existing content");
    const auto link = fixture.root / "folder-link"; fs::create_directory_symlink(folder, link);
    helper.call("createDirectory", link, {}, nullptr, false);
    check(fs::is_symlink(link), "Folder creation replaced an existing link");
    const auto dangling = fixture.root / "dangling"; fs::create_symlink(fixture.root / "absent", dangling);
    helper.call("createDirectory", dangling, {}, nullptr, false);
    check(fs::is_symlink(dangling) && !fs::exists(fixture.root / "absent"), "Folder creation followed a dangling link");
    helper.call("createDirectory", fixture.root / "missing" / "child", {}, nullptr, false);
    helper.call("createFile", fixture.root / "missing" / "child.txt", {{"size", "0"}}, &empty, false);
    check(!fs::exists(fixture.root / "missing"), "Creation unexpectedly made intermediate folders");
    helper.call("createDirectory", fixture.root / "CON");
    helper.call("createDirectory", fixture.root / "con");
    check(fs::is_directory(fixture.root / "CON") && fs::is_directory(fixture.root / "con"), "Folder creation lost Linux name semantics");
    // Nested creation reuses real intermediate directories, while the final
    // component retains the existing no-overwrite behavior.
    const Message intermediate{{"allowExisting", "1"}};
    check(field(helper.call("createDirectory", folder, intermediate).metadata, "created") == "0", "Existing intermediate folder was reported as newly created");
    const auto nested = folder / "path" / "to";
    helper.call("createDirectory", nested.parent_path(), intermediate);
    helper.call("createDirectory", nested, intermediate);
    helper.call("createFile", nested / "file.md", {{"size", "0"}}, &empty);
    check(fs::is_regular_file(nested / "file.md") && fs::file_size(nested / "file.md") == 0, "Nested file creation failed");
    helper.call("createDirectory", nested, intermediate);
    helper.call("createDirectory", nested / "folder");
    check(fs::is_directory(nested / "folder"), "Nested folder creation failed");
    helper.call("createDirectory", file, intermediate, nullptr, false);
    helper.call("createDirectory", link, intermediate, nullptr, false);
    helper.call("createDirectory", dangling, intermediate, nullptr, false);
    check(disk(file) == "keep existing content" && fs::is_symlink(link) && fs::is_symlink(dangling), "Intermediate folder handling changed an existing item");
    fs::remove_all(folder / "path");
    for (const auto& entry : fs::directory_iterator(folder)) check(entry.path() == file, "Failed creation left a temporary file");
    helper.eof();
}
void batchedListings(const std::string& executable) {
    Fixture fixture;
    const auto empty = fixture.root / "empty", small = fixture.root / "small";
    fs::create_directory(empty); fs::create_directory(small);
    const auto unusual = small / "日本🙂 quote\" back\\slash\n.txt";
    write(unusual, "responsive");
    std::set<std::string> rootPaths{empty.string(), small.string()}, indexedPaths{unusual.string()};
    for (int i = 0; i < 600; ++i) {
        const auto path = fixture.root / ("entry-" + std::to_string(i) + '-' + std::string(120, 'x') + ".txt");
        write(path, "file"); rootPaths.insert(path.string()); indexedPaths.insert(path.string());
    }
    Helper helper(executable); helper.hello(); helper.call("connect", fixture.root);
    check(helper.call("listDirectory", empty).entries.empty(), "An empty listing did not complete");
    const Message deletionCheck{{"requireAccess", "1"}};
    check(helper.call("listDirectory", empty, deletionCheck).entries.empty(), "Deletion check did not recognize an empty WSL folder");
    write(empty / ".hidden", "keep");
    const auto hidden = helper.call("listDirectory", empty, deletionCheck);
    check(hidden.entries.size() == 1 && field(hidden.entries[0], "name") == ".hidden", "Deletion check treated hidden WSL contents as empty");
    fs::remove(empty / ".hidden");
    helper.call("listDirectory", fixture.root / "missing", deletionCheck, nullptr, false);
    const auto single = helper.call("listDirectory", small);
    check(single.entries.size() == 1 && field(single.entries[0], "path") == unusual.string(),
        "A short listing tail was delayed, lost or changed an escaped name");
    const auto listed = helper.call("listDirectory", fixture.root);
    std::set<std::string> paths;
    for (const auto& entry : listed.entries) paths.insert(field(entry, "path"));
    check(paths == rootPaths && listed.entries.size() == rootPaths.size(), "Batched directory listing lost or duplicated entries");
    const auto index = helper.request({{"op", "indexFiles"}, {"path", fixture.root.string()}});
    const auto read = helper.request({{"op", "readFile"}, {"path", unusual.string()}});
    check(helper.wait(read).bytes == "responsive", "Listing batches corrupted a concurrent binary file response");
    const auto indexed = helper.wait(index); paths.clear();
    for (const auto& entry : indexed.entries) paths.insert(field(entry, "path"));
    check(paths == indexedPaths && indexed.entries.size() == indexedPaths.size(),
        "Batched recursive indexing lost entries or crossed response IDs");
    helper.call("listDirectory", fixture.root / "missing", {}, nullptr, false);
    check(helper.call("readFile", unusual).bytes == "responsive", "A listing error broke the shared connection");
    helper.eof();
}
void files(const std::string& executable) {
    Fixture fixture; const auto a = fixture.root/"A.cpp", b = fixture.root/"a.cpp", unusual = fixture.root/"quote' $ \\ file.cpp";
    write(a,"upper"); write(b,"lower"); write(unusual,"日本語\r\n"); write(fixture.root/"empty","");
    fs::create_directory(fixture.root/"src"); fs::create_directory_symlink(fixture.root/"src",fixture.root/"directory-link");
    write(fixture.root/fs::path(std::string("invalid-\xff",9)),"bytes");
    Helper helper(executable); helper.hello();
    check(field(helper.call("connect",fixture.root).metadata,"path") == fixture.root.string(),"Project connection changed path");
    const auto listed = helper.call("listDirectory",fixture.root); std::set<std::string> names; bool unsupported = false;
    for (const auto& entry : listed.entries) { names.insert(field(entry,"name")); unsupported = unsupported || field(entry,"unsupported") == "1"; }
    check(names.count("A.cpp") && names.count("a.cpp") && names.count(unusual.filename().string()) && unsupported,"Linux listing lost names or encoding diagnostics");
    const auto indexed = helper.call("indexFiles",fixture.root); for (const auto& item : indexed.entries) check(field(item,"path").find("directory-link/") == std::string::npos,"Index followed a directory link");
    const auto image = fixture.root/"src"/"paste-2026-10-27T08-03-09.png";
    const std::string imageBytes("\x89PNG\r\n\x1a\n\0binary", 15), otherImage = "replacement";
    helper.call("createFile",image,{{"size",std::to_string(imageBytes.size())}},&imageBytes);
    check(disk(image) == imageBytes,"New image bytes were changed or saved in the wrong folder");
    helper.call("createFile",image,{{"size",std::to_string(otherImage.size())}},&otherImage,false);
    check(disk(image) == imageBytes,"Image collision overwrote an existing file");
    const auto imageLink = fixture.root/"image-link.png"; fs::create_symlink(image,imageLink);
    helper.call("createFile",imageLink,{{"size",std::to_string(otherImage.size())}},&otherImage,false);
    check(fs::is_symlink(imageLink) && disk(image) == imageBytes,"Image creation followed or replaced an existing symlink");
    helper.call("createFile",fixture.root/"src",{{"size",std::to_string(imageBytes.size())}},&imageBytes,false);
    helper.call("createFile",fixture.root/"missing"/"image.png",{{"size",std::to_string(imageBytes.size())}},&imageBytes,false);
    for (const auto& entry : fs::directory_iterator(image.parent_path())) check(entry.path().filename().string().find(".poppy-paste-") != 0,"Image creation leaked a temporary file");
    check(helper.call("readFile",unusual).bytes == disk(unusual),"UTF-8 bytes changed");
    check(helper.call("readFile",fixture.root/"empty").last,"Empty file omitted final chunk");
    const std::string utf16("\xff\xfe\x41\0\r\0\n\0",8); write(fixture.root/"utf16",utf16); check(helper.call("readFile",fixture.root/"utf16").bytes == utf16,"UTF-16 bytes changed");
    const std::string maximum(poppy::maxFileBytes,'x'); write(fixture.root/"maximum",maximum); check(helper.call("readFile",fixture.root/"maximum").bytes == maximum,"Maximum file did not round-trip");
    write(fixture.root/"too-large",maximum+'x'); helper.call("readFile",fixture.root/"too-large",{},nullptr,false);
    check(!mkfifo((fixture.root/"fifo").c_str(),0600),"Cannot create FIFO"); helper.call("readFile",fixture.root/"fifo",{},nullptr,false);
    auto baseline = helper.call("readFile",a); const std::string changed = "edited\r\n"; const auto oldVersion = version(baseline);
    chmod(a.c_str(),0751); baseline = helper.call("readFile",a);
    auto saved = helper.call("saveFile",a,{{"version",version(baseline)},{"size",std::to_string(changed.size())}},&changed);
    check(disk(a) == changed && !version(saved).empty(),"Atomic save failed"); struct stat mode{}; stat(a.c_str(),&mode); check((mode.st_mode & 0777) == 0751,"Save lost executable permissions");
    helper.call("saveFile",a,{{"version",oldVersion},{"size",std::to_string(changed.size())}},&changed,false); check(disk(a) == changed,"Conflict overwrote the file");
    baseline = helper.call("readFile",b); write(b,"externally changed"); helper.call("saveFile",b,{{"version",version(baseline)},{"size",std::to_string(changed.size())}},&changed,false); check(disk(b) == "externally changed","External edit was overwritten");
    const auto symlink = fixture.root/"file-link"; fs::create_symlink(a.filename(),symlink); baseline = helper.call("readFile",symlink);
    const std::string linkText = "saved through link"; helper.call("saveFile",symlink,{{"version",version(baseline)},{"size",std::to_string(linkText.size())}},&linkText); check(fs::is_symlink(symlink) && disk(a) == linkText,"Saving replaced a symbolic link");
    baseline = helper.call("readFile",symlink); fs::remove(symlink); fs::create_symlink(b.filename(),symlink); helper.call("saveFile",symlink,{{"version",version(baseline)},{"size",std::to_string(changed.size())}},&changed,false);
    fs::create_hard_link(a,fixture.root/"hard-link"); baseline = helper.call("readFile",a); helper.call("saveFile",a,{{"version",version(baseline)},{"size",std::to_string(changed.size())}},&changed,false);
    fs::remove(fixture.root/"hard-link");
    if (!setxattr(a.c_str(),"user.poppy-test","x",1,0)) { baseline = helper.call("readFile",a); helper.call("saveFile",a,{{"version",version(baseline)},{"size",std::to_string(changed.size())}},&changed,false); removexattr(a.c_str(),"user.poppy-test"); }
    auto info = helper.call("stat",a); helper.call("renameResource",a,{{"name","a.cpp"},{"version",version(info)}},nullptr,false); check(fs::exists(a) && fs::exists(b),"Rename overwrote another file");
    helper.call("renameResource",a,{{"name","CON"},{"version",version(info)}}); check(fs::exists(fixture.root/"CON"),"Linux reserved-name rename failed");
    info = helper.call("stat",b); helper.call("renameResource",b,{{"name","../escape"},{"version",version(info)}},nullptr,false);
    // The project folder check reports a deleted folder as missing instead of failing.
    check(field(helper.call("stat",fixture.root,{{"followLinks","1"},{"allowMissing","1"}}).metadata,"directory") == "1","An existing folder was not reported");
    const auto deleted = helper.call("stat",fixture.root/"deleted-project",{{"followLinks","1"},{"allowMissing","1"}});
    check(field(deleted.metadata,"missing") == "1" && field(deleted.metadata,"error").empty(),"A deleted folder was not reported as missing");
    check(field(helper.call("stat",b/"child",{{"followLinks","1"},{"allowMissing","1"}}).metadata,"missing") == "1","A path below a file was not reported as missing");
    helper.call("stat",fixture.root/"deleted-project",{},nullptr,false);
    write(fixture.root/"notify","external update"); check(helper.event(),"inotify did not request a refresh");
    helper.eof();
}
void windowSaves(const std::string& executable) {
    Fixture fixture;
    const auto file = fixture.root / "large 日本語.csv";
    std::string text;
    for (int i = 0; text.size() < 3 * poppy::maxFileWindowBytes; ++i) text += std::to_string(i) + u8",値" + std::to_string(i) + "\r\n";
    write(file, text); chmod(file.c_str(), 0640);
    Helper helper(executable); helper.hello(); helper.call("connect", fixture.root);
    auto window = helper.call("readFile", file, {{"readMode", "window"}, {"offset", std::to_string(text.size() / 2)}});
    const auto offset = number(window.metadata, "offset"), end = number(window.metadata, "endOffset");
    check(windowVersion(window) && offset > 0 && end < text.size() && window.bytes == text.substr(offset, end - offset), "A window to save was not read with its version");
    const auto splice = [&](const Result& from, const std::string& original, const std::string& replacement, uint64_t at, bool ok = true) {
        const auto body = original + replacement;
        return helper.call("spliceFile", file, {{"version", version(from)}, {"offset", std::to_string(at)}, {"fileBytes", field(from.metadata, "fileBytes")},
            {"originalSize", std::to_string(original.size())}, {"size", std::to_string(body.size())}}, &body, ok);
    };
    // Only the window's bytes change, also when the edit changes its length.
    auto edited = window.bytes; const auto row = edited.find('\n') + 1; edited.insert(row, u8"新しい,\"引用,符\"\r\n");
    const auto saved = splice(window, window.bytes, edited, offset);
    auto expected = text.substr(0, offset) + edited + text.substr(end);
    struct stat mode{}; stat(file.c_str(), &mode);
    check(disk(file) == expected && windowVersion(saved) && version(saved) != version(window) && (mode.st_mode & 0777) == 0640, "A window save changed more than the window or lost the file mode");
    for (const auto& entry : fs::directory_iterator(fixture.root)) check(entry.path().filename().string().find(".poppy-save-") != 0, "A window save leaked its temporary file");
    // The saved version names the file just written. The old one is stale.
    splice(window, window.bytes, edited, offset, false);
    check(disk(file) == expected, "A stale window version overwrote the saved file");
    Result next{}; next.metadata = saved.metadata; next.metadata["fileBytes"] = std::to_string(expected.size());
    splice(next, window.bytes, edited, offset, false);
    check(disk(file) == expected, "A window whose bytes changed was saved over");
    const auto again = splice(next, edited, window.bytes, offset);
    check(disk(file) == text, "A saved window could not be saved again with the returned version");
    // External writes, including appends, are conflicts.
    window = helper.call("readFile", file, {{"readMode", "window"}, {"offset", "0"}});
    { std::ofstream stream(file, std::ios::binary | std::ios::app); stream << "appended\n"; }
    splice(window, window.bytes, "x" + window.bytes.substr(1), number(window.metadata, "offset"), false);
    check(disk(file) == text + "appended\n", "A window save lost an external append");
    window = helper.call("readFile", file, {{"readMode", "window"}, {"offset", "0"}});
    const auto bytes = window.bytes;
    helper.call("spliceFile", file, {{"version", version(window)}, {"offset", "0"}, {"fileBytes", field(window.metadata, "fileBytes")}, {"originalSize", std::to_string(bytes.size() + 1)}, {"size", std::to_string(bytes.size())}}, &bytes, false);
    // A window's version never saves a whole file.
    const std::string whole = "whole";
    helper.call("saveFile", file, {{"version", version(window)}, {"size", std::to_string(whole.size())}}, &whole, false);
    check(disk(file) == text + "appended\n", "A window version replaced the whole file");
    helper.eof();
}
void largeFiles(const std::string& executable) {
    Fixture fixture;
    const auto file = fixture.root / "large 日本語.log";
    write(file, "log\n");
    const uint64_t sparseSize = 5ull * 1024 * 1024 * 1024 + 17;
    fs::resize_file(file, sparseSize);
    const auto entries = [](int first, int last) {
        std::string text;
        for (int i = first; i < last; ++i) text += std::to_string(i) + u8" 日本😀\r\n";
        return text;
    };
    const auto append = [&](const std::string& text) { std::ofstream stream(file, std::ios::binary | std::ios::app); stream << text; stream.close(); check(!stream.fail(), "Cannot append to a sparse log"); };
    append(entries(0, 140));
    Helper helper(executable); helper.hello(); helper.call("connect", fixture.root);
    helper.call("readFile", file, {}, nullptr, false);
    // A multi-GB preview opens at the beginning. A reload that follows the
    // end asks for the last window instead.
    auto snapshot = helper.call("readFile", file, {{"readMode", "preview"}, {"offset", "0"}});
    check(snapshot.bytes == "log\n" && number(snapshot.metadata, "offset") == 0 && number(snapshot.metadata, "endOffset") == 4 &&
        field(snapshot.metadata, "tail") == "1" && windowVersion(snapshot), "A multi-GB preview did not open its beginning as a window");
    snapshot = helper.call("readFile", file, {{"readMode", "preview"}, {"offset", "18446744073709551615"}});
    check(snapshot.bytes == entries(1, 140) && field(snapshot.metadata, "tail") == "1" && windowVersion(snapshot), "A multi-GB preview did not read its end as a window");
    check(number(snapshot.metadata, "fileBytes") == fs::file_size(file) && number(snapshot.metadata, "offset") > 0xffffffffull && snapshot.bytes.size() <= poppy::maxFileWindowBytes, "Sparse log metadata overflowed or exceeded the receive bound");
    check(number(snapshot.metadata, "endOffset") == fs::file_size(file), "A preview of the end did not identify EOF");
    helper.call("readFile", file, {{"readMode", "preview"}}, nullptr, false);
    const std::string edited = "must not overwrite a partial file";
    helper.call("saveFile", file, {{"version", version(snapshot)}, {"size", std::to_string(edited.size())}}, &edited, false);
    check(fs::file_size(file) == number(snapshot.metadata, "fileBytes"), "A partial snapshot could overwrite the full file");
    const uint64_t middle = 4ull * 1024 * 1024 * 1024 + 123;
    const std::string marker = u8"\nMIDDLE 日本😀\r\n";
    {
        std::fstream stream(file, std::ios::binary | std::ios::in | std::ios::out);
        stream.seekp(static_cast<std::streamoff>(middle)); stream.write(marker.data(), static_cast<std::streamsize>(marker.size())); stream.close();
        check(!stream.fail(), "Cannot write a sparse log's middle marker");
    }
    auto range = helper.call("readFile", file, {{"readMode", "window"}, {"offset", std::to_string(middle + 1)}});
    check(range.bytes == marker.substr(1) && number(range.metadata, "offset") == middle + 1 && number(range.metadata, "endOffset") == middle + marker.size(), "An arbitrary multi-GB range did not read its requested lines");
    check(field(range.metadata, "tail") == "1" && windowVersion(range) && range.bytes.size() <= poppy::maxFileWindowBytes, "An arbitrary file range lost its window version or became unbounded");
    range = helper.call("readFile", file, {{"readMode", "window"}, {"offset", "0"}});
    check(range.bytes == "log\n" && number(range.metadata, "offset") == 0, "A start jump did not read the beginning of a sparse log");
    range = helper.call("readFile", file, {{"readMode", "window"}, {"offset", "18446744073709551615"}});
    check(range.bytes == entries(1, 140) && number(range.metadata, "endOffset") == fs::file_size(file), "A byte offset beyond EOF did not clamp to the last window");
    for (const auto& offset : {"-1", "18446744073709551616", "abc"}) helper.call("readFile", file, {{"readMode", "window"}, {"offset", offset}}, nullptr, false);
    helper.call("readFile", file, {{"readMode", "window"}}, nullptr, false);
    // Files above the line index limit show byte offsets instead of lines.
    check(field(range.metadata, "chunkLines").empty(), "A file above the line index limit reported a line count prefix");
    helper.call("scanLines", file, {{"from", "0"}}, nullptr, false);
    append(entries(140, 170));
    snapshot = helper.call("readFile", file, {{"readMode", "tail"}});
    check(snapshot.bytes == entries(70, 170), "A sparse file tail did not advance after appending");
    const auto link = fixture.root / "alias.log";
    fs::create_symlink(file.filename(), link);
    check(helper.call("readFile", link, {{"readMode", "tail"}}).bytes == snapshot.bytes, "A large symlink target could not be tailed");
    const auto linked = helper.call("readFile", link, {{"readMode", "preview"}, {"offset", "0"}});
    check(linked.bytes == "log\n" && field(linked.metadata, "tail") == "1", "A large symlink target could not be previewed");
    fs::rename(file, fixture.root / "rotated.log"); write(file, "new log\n");
    snapshot = helper.call("readFile", file, {{"readMode", "tail"}});
    check(snapshot.bytes == "new log\n" && field(snapshot.metadata, "tail") == "1" && number(snapshot.metadata, "offset") == 0, "Log rotation did not retain read-only tail mode");
    range = helper.call("readFile", file, {{"readMode", "window"}, {"offset", std::to_string(middle)}});
    check(range.bytes == "new log\n" && number(range.metadata, "offset") == 0 && number(range.metadata, "endOffset") == 8 && windowVersion(range), "A byte request from before rotation did not clamp to the replacement file");
    append(entries(0, 140));
    check(helper.call("readFile", file, {{"readMode", "tail"}}).bytes == entries(40, 140), "A truncated tail did not resume growing");
    for (const auto& offset : {"0", "18446744073709551615"}) {
        snapshot = helper.call("readFile", file, {{"readMode", "preview"}, {"offset", offset}});
        check(snapshot.bytes == disk(file) && field(snapshot.metadata, "tail") == "0" && !version(snapshot).empty(), "Small previews lost full-file editing");
    }
    write(file, "");
    snapshot = helper.call("readFile", file, {{"readMode", "tail"}});
    check(snapshot.bytes.empty() && snapshot.last && field(snapshot.metadata, "tail") == "1", "An empty tailed file omitted its final chunk");
    range = helper.call("readFile", file, {{"readMode", "window"}, {"offset", "18446744073709551615"}});
    check(range.bytes.empty() && range.last && number(range.metadata, "endOffset") == 0, "An empty byte window lost its EOF marker or final chunk");
    helper.call("readFile", file, {{"readMode", "unsupported"}}, nullptr, false);
    // Line counts arrive as little-endian newline counts per index chunk.
    write(file, entries(0, 200000));
    const auto text = disk(file);
    const auto counts = [](const Result& result) {
        std::vector<uint64_t> values;
        for (size_t at = 0; at + 4 <= result.bytes.size(); at += 4) {
            uint64_t value = 0;
            for (size_t i = 0; i < 4; ++i) value |= static_cast<uint64_t>(static_cast<unsigned char>(result.bytes[at + i])) << (8 * i);
            values.push_back(value);
        }
        return values;
    };
    auto scan = helper.call("scanLines", file, {{"from", "0"}});
    auto chunks = counts(scan);
    check(number(scan.metadata, "fileBytes") == text.size() && field(scan.metadata, "format") == "utf8" && chunks.size() == (text.size() + poppy::lineIndexChunkBytes - 1) / poppy::lineIndexChunkBytes, "A line count did not cover the file");
    uint64_t total = 0; for (const auto value : chunks) total += value;
    check(total == 200000 && chunks[1] == static_cast<uint64_t>(std::count(text.begin() + poppy::lineIndexChunkBytes, text.begin() + 2 * poppy::lineIndexChunkBytes, '\n')), "A line count miscounted newlines");
    scan = helper.call("scanLines", file, {{"from", std::to_string(poppy::lineIndexChunkBytes)}});
    check(counts(scan).size() == chunks.size() - 1 && counts(scan)[0] == chunks[1], "A continued line count did not start at its offset");
    helper.call("scanLines", file, {{"from", "1"}}, nullptr, false);
    range = helper.call("readFile", file, {{"readMode", "window"}, {"offset", std::to_string(text.size() / 2)}});
    const auto offset = number(range.metadata, "offset");
    const auto start = offset / poppy::lineIndexChunkBytes * poppy::lineIndexChunkBytes;
    check(number(range.metadata, "chunkLines") == static_cast<uint64_t>(std::count(text.begin() + static_cast<std::ptrdiff_t>(start), text.begin() + static_cast<std::ptrdiff_t>(offset), '\n')), "A window reported a wrong line count prefix");
    helper.eof();
}
void moving(const std::string& executable) {
    Fixture fixture;
    const auto source = fixture.root / "source", target = fixture.root / "target 日本語";
    fs::create_directories(source / "folder" / "nested"); fs::create_directory(target);
    const std::string name = "file 日本語 \\ '$.txt", bytes = "unsaved baseline\r\n";
    write(source / name, bytes); write(target / name, "collision");
    write(source / "folder" / "nested" / "child.txt", "child");
    Helper helper(executable); helper.hello(); helper.call("connect", fixture.root);
    auto move = [&](const fs::path& from, const fs::path& parent, bool success = true, std::string expectedVersion = {}) {
        if (expectedVersion.empty()) expectedVersion = version(helper.call("stat", from));
        helper.call("renameResource", from, {{"name", from.filename().string()}, {"parent", parent.string()}, {"version", expectedVersion}}, nullptr, success);
    };
    move(source / name, target, false);
    check(disk(source / name) == bytes && disk(target / name) == "collision", "Move overwrote an existing file or removed its source");
    fs::remove(target / name);
    move(source / name, target, false, "stale-version");
    move(source / name, fixture.root / "missing", false);
    move(source / name, "relative", false);
    const auto link = fixture.root / "target-link"; fs::create_directory_symlink(target, link);
    move(source / name, link, false);
    check(disk(source / name) == bytes && !fs::exists(target / name), "Failed move changed the source or followed a destination link");
    chmod((source / name).c_str(), 0751);
    move(source / name, target);
    struct stat mode{}; stat((target / name).c_str(), &mode);
    check(!fs::exists(source / name) && disk(target / name) == bytes && (mode.st_mode & 0777) == 0751,
        "File move changed its name, bytes or permissions");
    // The new version can be used to save after the path change.
    const auto baseline = helper.call("readFile", target / name); const std::string edited = "edited after moving\n";
    helper.call("saveFile", target / name, {{"version", version(baseline)}, {"size", std::to_string(edited.size())}}, &edited);
    check(disk(target / name) == edited, "Cannot save a moved file");
    move(source / "folder", source / "folder" / "nested", false);
    fs::create_directory(target / "folder"); move(source / "folder", target, false);
    check(disk(source / "folder" / "nested" / "child.txt") == "child" && fs::is_empty(target / "folder"),
        "Folder collision or descendant move changed the source");
    fs::remove(target / "folder"); move(source / "folder", target);
    check(!fs::exists(source / "folder") && disk(target / "folder" / "nested" / "child.txt") == "child", "Folder move lost descendants");
    move(target / "folder", fixture.root);
    check(disk(fixture.root / "folder" / "nested" / "child.txt") == "child", "Cannot move a folder back to the project root");
    helper.eof();
}
void copying(const std::string& executable) {
    Fixture fixture, outside;
    const auto source = fixture.root / "source 日本語", target = fixture.root / "target";
    fs::create_directories(source / "nested" / "empty"); fs::create_directory(target);
    write(source / "nested" / "data\\name.txt", "copied bytes");
    chmod((source / "nested" / "data\\name.txt").c_str(), 0751);
    fs::create_symlink("nested/data\\name.txt", source / "link");
    Helper helper(executable); helper.hello(); helper.call("connect", fixture.root);
    helper.call("copyResource", source, {{"destination", (target / "copy 日本語").string()}});
    check(disk(target / "copy 日本語" / "nested" / "data\\name.txt") == "copied bytes" &&
        fs::is_symlink(target / "copy 日本語" / "link") && fs::exists(source / "nested" / "data\\name.txt"), "WSL copy lost contents, a link or its source");
    struct stat info{}; stat((target / "copy 日本語" / "nested" / "data\\name.txt").c_str(), &info);
    check((info.st_mode & 0777) == 0751, "WSL copy lost file permissions");
    const auto connection = poppy::ResourceId::wsl("Ubuntu", target.string(), "alice");
    const auto shellFolder = poppy::explorerShellPath(connection.at(source.string()));
    check(shellFolder.has_value(), "A WSL folder cannot be copied to the Shell clipboard");
    const auto importedFolder = poppy::explorerClipboardPath(*shellFolder, connection);
    check(importedFolder.sameAuthority(connection), "A Shell WSL folder lost the selected connection");
    helper.call("copyResource", fs::u8path(importedFolder.u8string()), {{"destination", (target / "from shell").string()}});
    check(disk(target / "from shell" / "nested" / "data\\name.txt") == "copied bytes" && fs::is_empty(target / "from shell" / "nested" / "empty"),
        "A WSL folder imported from the Shell clipboard lost files or empty directories");
    write(source / "file 日本語.txt", "individual file");
    const auto shellFile = poppy::explorerShellPath(connection.at((source / "file 日本語.txt").string()));
    check(shellFile.has_value(), "A WSL file cannot be copied to the Shell clipboard");
    const auto importedFile = poppy::explorerClipboardPath(*shellFile, connection);
    helper.call("copyResource", fs::u8path(importedFile.u8string()), {{"destination", (target / "file 日本語.txt").string()}});
    check(disk(target / "file 日本語.txt") == "individual file" && disk(source / "file 日本語.txt") == "individual file",
        "A WSL file imported from the Shell clipboard lost contents or its source");
    helper.call("copyResource", fixture.root, {{"destination", (outside.root / "project root").string()}});
    check(disk(outside.root / "project root" / source.filename() / "file 日本語.txt") == "individual file",
        "The connected WSL project root could not be copied to another project");
    helper.call("copyResource", source, {{"destination", (target / "copy 日本語").string()}}, nullptr, false);
    helper.call("copyResource", source, {{"destination", (source / "nested" / "recursive").string()}}, nullptr, false);
    helper.call("copyResource", source, {{"destination", "relative"}}, nullptr, false);
    check(!fs::exists(source / "nested" / "recursive"), "Rejected WSL copy created a recursive destination");
    // Windows imports arrive as absolute paths resolved by the destination's
    // wslpath. They may live outside the project and exceed the preview limit.
    const auto imported = outside.root / "Windows import 日本語";
    fs::create_directories(imported / "empty");
    const std::string binary("Windows\0bytes\r\n", 15);
    write(imported / "binary.bin", binary);
    write(imported / "large.bin", "large"); fs::resize_file(imported / "large.bin", 20 * 1024 * 1024);
    helper.call("copyResource", imported, {{"destination", (target / "Windows import").string()}, {"rejectLinks", "1"}});
    check(disk(target / "Windows import" / "binary.bin") == binary && fs::is_empty(target / "Windows import" / "empty") &&
        fs::file_size(target / "Windows import" / "large.bin") == 20 * 1024 * 1024 && disk(imported / "binary.bin") == binary,
        "Importing a Windows folder lost binary data, empty folders, large files or its source");
    fs::create_symlink("binary.bin", imported / "link");
    helper.call("copyResource", imported, {{"destination", (target / "rejected import").string()}, {"rejectLinks", "1"}}, nullptr, false);
    check(!fs::exists(target / "rejected import"), "A rejected Windows import published a partial folder");
    helper.call("copyResource", imported / "binary.bin", {{"destination", (target / "Windows import" / "binary.bin").string()}, {"rejectLinks", "1"}}, nullptr, false);
    check(disk(target / "Windows import" / "binary.bin") == binary, "A Windows import overwrote an existing file");
    for (const auto& entry : fs::directory_iterator(target))
        check(entry.path().filename().string().rfind(".poppy-copy-", 0) != 0, "A Windows import leaked staging data");
    helper.eof();
}
void explorerHistory(const std::string& executable) {
    Fixture fixture, outside; const auto root = fixture.root / "project";
    fs::create_directory(root);
    Helper helper(executable); helper.hello(); helper.call("connect", root);
    poppy::ExplorerHistory history;
    const auto resource = [](const fs::path& path) { return poppy::ResourceId::wsl("Ubuntu", path.string()); };
    const auto rename = [&](const poppy::ResourceId& from, const poppy::ResourceId& to) -> std::wstring {
        const auto info = helper.call("stat", fs::path(from.u8string()));
        const auto result = helper.call("renameResource", fs::path(from.u8string()),
            {{"name", to.filename().u8string()}, {"parent", to.parent_path().u8string()}, {"version", version(info)}}, nullptr, !fs::exists(fs::path(to.u8string())));
        return field(result.metadata, "error").empty() ? L"" : L"Collision";
    };
    const auto folder = root / "new 日本語", backup = fixture.root / ".poppy-undo-folder", file = folder / "child.txt";
    helper.call("createDirectory", folder); const std::string bytes = "preserved contents\r\n";
    helper.call("createFile", file, {{"size", std::to_string(bytes.size())}}, &bytes);
    chmod(file.c_str(), 0751);
    write(outside.root / "keep", "outside link target"); fs::create_directory_symlink(outside.root, folder / "link");
    history.record({resource(backup), resource(folder), poppy::ExplorerEditKind::Create});
    check(history.replay(false, rename).empty() && !fs::exists(folder) && disk(backup / "child.txt") == bytes, "WSL folder undo did not remove/preserve descendants");
    fs::create_directory(folder);
    check(!history.replay(true, rename).empty() && fs::is_empty(folder) && history.next(true), "WSL redo overwrote an existing folder or discarded history");
    fs::remove(folder);
    check(history.replay(true, rename).empty() && disk(file) == bytes && fs::is_symlink(folder / "link"), "WSL redo lost contents or links");
    struct stat info{}; stat(file.c_str(), &info); check((info.st_mode & 0777) == 0751, "WSL undo/redo changed file permissions");
    history.replay(false, rename);
    for (const auto& path : history.clear()) helper.call("removeResource", fs::path(path.u8string()));
    check(!fs::exists(backup) && disk(outside.root / "keep") == "outside link target", "WSL backup cleanup leaked a folder or followed a link");
    const auto single = root / "single.txt", fileBackup = fixture.root / ".poppy-undo-file";
    helper.call("createFile", single, {{"size", std::to_string(bytes.size())}}, &bytes);
    history.record({resource(fileBackup), resource(single), poppy::ExplorerEditKind::Create});
    check(history.replay(false, rename).empty() && !fs::exists(single), "WSL file creation undo failed");
    check(history.replay(true, rename).empty() && disk(single) == bytes, "WSL file creation redo failed");
    const auto baseline = helper.call("readFile", single); const std::string edited = "saved after redo";
    helper.call("saveFile", single, {{"version", version(baseline)}, {"size", std::to_string(edited.size())}}, &edited);
    history.replay(false, rename);
    for (const auto& path : history.clear()) helper.call("removeResource", fs::path(path.u8string()));
    check(!fs::exists(fileBackup), "WSL file backup cleanup failed");
    helper.call("removeResource", fileBackup); // Missing backups are already clean.
    helper.call("createDirectory", folder);
    helper.call("createFile", file, {{"size", std::to_string(bytes.size())}}, &bytes);
    chmod(file.c_str(), 0751); fs::create_directory_symlink(outside.root, folder / "link");
    check(rename(resource(folder), resource(backup)).empty(), "WSL folder deletion failed");
    history.record({resource(folder), resource(backup), poppy::ExplorerEditKind::Delete});
    check(history.replay(false, rename).empty() && disk(file) == bytes && fs::is_symlink(folder / "link"), "WSL deletion undo lost contents or links");
    stat(file.c_str(), &info); check((info.st_mode & 0777) == 0751, "WSL deletion undo changed permissions");
    const auto restored = helper.call("readFile", file);
    helper.call("saveFile", file, {{"version", version(restored)}, {"size", std::to_string(edited.size())}}, &edited);
    check(history.replay(true, rename).empty() && !fs::exists(folder) && disk(backup / "child.txt") == edited, "WSL deletion redo lost saved changes");
    for (const auto& path : history.clear()) helper.call("removeResource", fs::path(path.u8string()));
    check(!fs::exists(backup) && disk(outside.root / "keep") == "outside link target", "WSL deleted-folder cleanup followed a link or leaked data");
    helper.eof();
}
void repositories(const std::string& executable) {
    Fixture fixture;
    const auto app = fixture.root / "app", client = app / "app-client", server = app / "app-server";
    fs::create_directories(client); fs::create_directories(server);
    Helper helper(executable); helper.hello(); helper.call("connect", app);
    auto git = [&](const fs::path& directory, std::vector<std::string> args) {
        Message message{{"argc", std::to_string(args.size())}};
        for (size_t i = 0; i < args.size(); ++i) message["arg" + std::to_string(i)] = args[i];
        auto result = helper.call("git", directory, std::move(message));
        check(number(result.metadata, "exitCode") == 0, result.bytes.c_str()); return result.bytes;
    };
    git(fixture.root, {"init", "--quiet", "--template=", "--initial-branch=main"});
    write(fixture.root / "unrelated.txt", "outside the opened folder\n");
    check(helper.call("gitRepositories", app).entries.empty(), "WSL discovery included an ancestor repository");
    for (const auto& directory : {client, server}) {
        git(directory, {"init", "--quiet", "--template=", "--initial-branch=main"});
        git(directory, {"config", "user.name", "Poppy Test"}); git(directory, {"config", "user.email", "poppy@example.invalid"});
        git(directory, {"config", "commit.gpgsign", "false"});
        write(directory / "same.txt", directory.filename().string() + "\n");
        git(directory, {"add", "."}); git(directory, {"commit", "-qm", directory.filename().string()});
    }
    auto scan = helper.call("gitRepositories", app);
    std::set<std::string> roots;
    for (const auto& entry : scan.entries) roots.insert(field(entry, "path"));
    check(roots == std::set<std::string>{client.string(), server.string()}, "WSL discovery missed siblings below a non-Git parent");
    write(client / "same.txt", "client edit\n"); write(server / "same.txt", "server edit\n");
    check(helper.event(), "A nested repository did not receive a watch");
    git(client, {"add", "same.txt"});
    check(git(client, {"status", "--porcelain=v1"}).find("M  same.txt") != std::string::npos &&
          git(server, {"status", "--porcelain=v1"}).find(" M same.txt") != std::string::npos, "WSL staging crossed repositories");
    check(git(server, {"log", "-1", "--format=%s"}) == "app-server\n", "WSL history used a sibling repository");
    const auto worktree = app / "worktree 日本語";
    git(client, {"worktree", "add", "--quiet", "--detach", worktree.string()});
    fs::create_directory_symlink(app, app / "loop");
    check(helper.call("gitRepositories", app).entries.size() == 3, "WSL discovery missed a gitfile or entered a directory link");
    fs::remove_all(server);
    check(helper.call("gitRepositories", app).entries.size() == 2, "WSL discovery retained a removed repository");
    helper.eof();
}
void protocolFailures(const std::string& executable) {
    { Helper helper(executable); helper.raw(std::string("\x7f\xff\xff\xff",4)); helper.eof(); }
    { Helper helper(executable); helper.raw(std::string("\0\0",2)); helper.eof(); }
    { Helper helper(executable); helper.hello(); helper.request({{"op","saveFile"},{"path","/tmp/unused"},{"size","1"},{"version","x"}}); helper.frame(dataFrame(2,1,true,"x")); helper.eof(); }
}
void installation(const std::string& executable) {
    Fixture fixture; const auto userHome = fixture.root/"home 日本語 ' $"; fs::create_directory(userHome);
    const auto hash = sha256(disk(executable)); const auto installed = userHome/".local/share/yumayo/Poppy/helpers"/(std::string(helperVersion)+'-'+hash)/"poppy-wsl-helper";
    { Helper helper(executable,userHome); helper.hello(); helper.eof(); }
    check(fs::exists(installed) && sha256(disk(installed)) == hash,"Bootstrap did not install the correct helper");
    const auto modified = fs::last_write_time(installed);
    {
        Helper helper(executable,userHome); helper.hello();
        check(fs::last_write_time(installed) == modified,"Bootstrap failed to reuse a verified helper");
        // Linux rejects truncating an executable that is still mapped (ETXTBSY).
        // Replace its directory entry instead, keeping this helper running to
        // cover a damaged installation while another process uses the old inode.
        const auto damaged = installed.parent_path()/"damaged-helper";
        write(damaged,"damaged helper"); fs::permissions(damaged,fs::perms::owner_all);
        fs::rename(damaged,installed);
        helper.eof();
    }
    { Helper helper(executable,userHome); helper.hello(); helper.eof(); }
    check(sha256(disk(installed)) == hash,"Bootstrap did not repair a checksum mismatch");
}
void gitAndCancellation(const std::string& executable) {
    Fixture fixture;
    {
        Helper helper(executable); helper.hello();
        auto git = [&](std::vector<std::string> args) { Message m{{"argc",std::to_string(args.size())}}; for (size_t i = 0; i < args.size(); ++i) m["arg"+std::to_string(i)] = args[i]; return helper.call("git",fixture.root,std::move(m)); };
        const auto available = git({"--version"});
        if (field(available.metadata,"exitCode") == "127") std::cout << "Git integration skipped: Git is not installed in the build container\n";
        else {
            check(field(available.metadata,"exitCode") == "0","Linux Git detection failed");
            check(field(git({"init","-q"}).metadata,"exitCode") == "0","Cannot initialize Linux Git fixture");
            write(fixture.root/"tracked 日本語.txt","before\n"); write(fixture.root/"delete.txt","delete\n"); write(fixture.root/"rename.txt","rename\n");
            git({"add","--","."}); check(field(git({"-c","user.name=Fixture","-c","user.email=fixture@example.invalid","commit","-qm","initial"}).metadata,"exitCode") == "0","Cannot commit Linux Git fixture");
            write(fixture.root/"tracked 日本語.txt","after\n"); fs::remove(fixture.root/"delete.txt"); git({"mv","rename.txt","renamed.txt"}); write(fixture.root/"untracked \\ '$.txt","untracked\n");
            const auto status = git({"--no-optional-locks","-c","core.fsmonitor=false","status","--porcelain=v1","-z","--untracked-files=all"});
            check(status.bytes.find("tracked 日本語.txt") != status.bytes.npos && status.bytes.find("delete.txt") != status.bytes.npos && status.bytes.find("renamed.txt") != status.bytes.npos && status.bytes.find("untracked \\ '$.txt") != status.bytes.npos && status.bytes.find('\0') != status.bytes.npos,"Linux Git lost porcelain NUL paths or change kinds");
            const auto diff = git({"diff","--no-ext-diff","--no-textconv","--patch","--","tracked 日本語.txt"}); check(diff.bytes.find("-before") != diff.bytes.npos && diff.bytes.find("+after") != diff.bytes.npos,"Linux Git patch was not returned");
            check(field(git({"add","--all","--"}).metadata,"exitCode") == "0","Cannot stage WSL changes for Unstage All Changes");
            write(fixture.root/"tracked 日本語.txt","partially staged\n");
            auto unstage = poppy::gitUnstageAllArguments(); unstage.erase(unstage.begin());
            check(field(git(std::move(unstage)).metadata,"exitCode") == "0" &&
                  field(git({"diff","--cached","--quiet"}).metadata,"exitCode") == "0" &&
                  disk(fixture.root/"tracked 日本語.txt") == "partially staged\n" && disk(fixture.root/"renamed.txt") == "rename\n" &&
                  disk(fixture.root/"untracked \\ '$.txt") == "untracked\n" && !fs::exists(fixture.root/"delete.txt") && !fs::exists(fixture.root/"rename.txt"),
                  "WSL Unstage All Changes left staged entries or changed working files");
            // Use the same discard plan through the helper, preserving its index.
            check(field(git({"add","--","tracked 日本語.txt"}).metadata,"exitCode") == "0", "Cannot partially stage WSL discard fixture");
            const auto indexBeforeDiscard = git({"ls-files","--stage","-z"}).bytes;
            write(fixture.root/"tracked 日本語.txt","discard this\n");
            git({"config","core.excludesFile","/dev/null"});
            write(fixture.root/".git/info/exclude","ignored.txt\n"); write(fixture.root/"ignored.txt","keep\n");
            const auto ignoredNames = poppy::gitIgnoredNames({"ignored.txt", "tracked 日本語.txt", "untracked \\ '$.txt"}, [&](auto args) -> std::optional<std::string> {
                args.erase(args.begin()); const auto result = git(std::move(args));
                if (number(result.metadata, "exitCode") > 1) return std::nullopt;
                return result.bytes;
            });
            check(ignoredNames == std::unordered_set<std::string>{"ignored.txt"}, "WSL Git ignore classification changed tracked or visible names");
            const auto discardStatus = git({"status","--porcelain=v1","-z","--untracked-files=all"});
            for (auto command : poppy::gitDiscardAllArguments(poppy::parseGitStatus(discardStatus.bytes))) {
                command.erase(command.begin());
                check(field(git(std::move(command)).metadata,"exitCode") == "0", "WSL discard command failed");
            }
            check(git({"ls-files","--stage","-z"}).bytes == indexBeforeDiscard &&
                  disk(fixture.root/"tracked 日本語.txt") == "partially staged\n" && disk(fixture.root/"delete.txt") == "delete\n" &&
                  disk(fixture.root/"rename.txt") == "rename\n" && !fs::exists(fixture.root/"renamed.txt") &&
                  !fs::exists(fixture.root/"untracked \\ '$.txt") && disk(fixture.root/"ignored.txt") == "keep\n",
                  "WSL Discard All Changes lost staged content, retained changes or removed ignored files");
            git({"config","user.name","Fixture"}); git({"config","user.email","fixture@example.invalid"});
            write(fixture.root/"tracked 日本語.txt","stash working\n");
            write(fixture.root/"stash \\ '$.txt","stash untracked\n");
            auto stash = poppy::gitStashUnstagedArguments(poppy::parseGitStatus(git({"status","--porcelain=v1","-z","--untracked-files=all"}).bytes));
            stash.erase(stash.begin());
            check(field(git(std::move(stash)).metadata,"exitCode") == "0" &&
                  git({"ls-files","--stage","-z"}).bytes == indexBeforeDiscard &&
                  disk(fixture.root/"tracked 日本語.txt") == "partially staged\n" && !fs::exists(fixture.root/"stash \\ '$.txt") &&
                  disk(fixture.root/"ignored.txt") == "keep\n" &&
                  git({"show","stash@{0}:tracked 日本語.txt"}).bytes == "stash working\n" &&
                  git({"show","stash@{0}^3:stash \\ '$.txt"}).bytes == "stash untracked\n",
                  "WSL Stash Unstaged Changes lost staged content or failed to save working and untracked files");
            write(fixture.root/"keep \\ '$.txt","keep untracked\n");
            write(fixture.root/"delete.txt","keep unstaged\n");
            auto stagedStash = poppy::gitStashStagedArguments(poppy::parseGitStatus(git({"status","--porcelain=v1","-z","--untracked-files=all"}).bytes));
            stagedStash.erase(stagedStash.begin());
            check(field(git(std::move(stagedStash)).metadata,"exitCode") == "0" &&
                  field(git({"diff","--cached","--quiet"}).metadata,"exitCode") == "0" &&
                  disk(fixture.root/"tracked 日本語.txt") == "before\n" && disk(fixture.root/"delete.txt") == "keep unstaged\n" &&
                  disk(fixture.root/"keep \\ '$.txt") == "keep untracked\n" && disk(fixture.root/"ignored.txt") == "keep\n" &&
                  git({"show","stash@{0}:tracked 日本語.txt"}).bytes == "partially staged\n" &&
                  git({"show","stash@{0}:delete.txt"}).bytes == "delete\n",
                  "WSL Stash Staged Changes failed to clear the index, save staged text or preserve unstaged/untracked/ignored files");
            git({"config", "commit.gpgsign", "false"});
            const auto commit = [&](const std::string& message, bool amend) {
                auto args = poppy::gitCommitArguments(poppy::parseGitStatus(git({"status", "--porcelain=v1", "-z", "--untracked-files=all"}).bytes), message, amend);
                args.erase(args.begin()); return git(std::move(args));
            };
            write(fixture.root/"tracked 日本語.txt", "committed index\n"); git({"add", "--", "tracked 日本語.txt"});
            write(fixture.root/"tracked 日本語.txt", "kept working\n");
            const std::string message = "--日本語 \"quote\" ' $(echo hi) `echo hi`\n\n# body\n";
            check(field(commit(message, false).metadata, "exitCode") == "0" &&
                  git({"show", "HEAD:tracked 日本語.txt"}).bytes == "committed index\n" &&
                  disk(fixture.root/"tracked 日本語.txt") == "kept working\n" && disk(fixture.root/"keep \\ '$.txt") == "keep untracked\n",
                  "WSL commit included unstaged content or changed working/untracked files");
            const auto object = git({"cat-file", "commit", "HEAD"}).bytes;
            check(object.substr(object.find("\n\n") + 2) == message, "WSL commit changed Unicode or shell characters in its message");
            const auto parent = git({"rev-parse", "HEAD^"}).bytes;
            check(field(commit("amended 日本語", true).metadata, "exitCode") == "0" &&
                  git({"rev-parse", "HEAD^"}).bytes == parent && git({"log", "-1", "--format=%s"}).bytes == "amended 日本語\n",
                  "WSL amend did not replace the message while keeping the parent");
            check(field(commit("", true).metadata, "exitCode") == "0" && git({"log", "-1", "--format=%s"}).bytes == "amended 日本語\n",
                  "A blank WSL amend did not retain the previous message");
        }
        helper.eof();
    }
    const auto bin = fixture.root/"bin"; fs::create_directory(bin);
    write(bin/"git","#!/bin/sh\nif [ \"$1\" = slow ]; then sleep 60 & echo $! > \"$2\"; wait; elif [ \"$1\" = large ]; then head -c 4194305 /dev/zero; else shift; printf '%s\\0' \"$@\"; fi\n"); chmod((bin/"git").c_str(),0700);
    const auto inherited = getenv("PATH"); const std::string previous = inherited ? inherited : ""; setenv("PATH",(bin.string()+":/usr/bin:/bin").c_str(),1); Helper helper(executable); setenv("PATH",previous.c_str(),1); helper.hello();
    const std::string argument = "日本語 '\" $() \\ path";
    auto response = helper.call("git",fixture.root,{{"argc","2"},{"arg0","arguments"},{"arg1",argument}}); check(response.bytes == argument+'\0',"Git arguments were interpreted by a shell");
    const auto pidFile = fixture.root/"git-child"; write(fixture.root/"readable","responsive");
    const auto oversized = helper.call("git",fixture.root,{{"argc","1"},{"arg0","large"}},nullptr,false);
    check(field(oversized.metadata,"error") == "Git output exceeds the 4 MiB limit" &&
        helper.call("readFile",fixture.root/"readable").bytes == "responsive",
        "Oversized Git output disconnected the helper or failed to report its limit");
    const auto slow = helper.request({{"op","git"},{"path",fixture.root.string()},{"argc","2"},{"arg0","slow"},{"arg1",pidFile.string()}});
    const auto deadline = std::chrono::steady_clock::now()+std::chrono::seconds(3); while (!fs::exists(pidFile) && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(std::chrono::milliseconds(10)); check(fs::exists(pidFile),"Slow Git fixture did not start");
    check(helper.call("readFile",fixture.root/"readable").bytes == "responsive","Git blocked file/control requests");
    helper.request({{"op","cancel"},{"target",std::to_string(slow)}}); helper.wait(slow,false);
    const auto child = static_cast<pid_t>(std::stol(disk(pidFile))); check(kill(child,0) < 0,"Cancelled Git left a descendant"); helper.eof();
}
void contentSearch(const std::string& executable) {
    Fixture fixture;
    write(fixture.root/"A.cpp", "needle\r\nNEEDLE\n"); write(fixture.root/"a.cpp", u8"日本🙂 needle\n");
    const auto unusual = fixture.root / "back\\slash\nquote' $ file.cpp"; write(unusual, "needle");
    fs::create_directory(fixture.root/"ignored"); write(fixture.root/"ignored"/"no.cpp", "needle");
    write(fixture.root/".gitignore", "ignored/\n");
    write(fixture.root/"binary", std::string("needle\0",7));
    check(!mkfifo((fixture.root/"fifo").c_str(),0600), "Cannot create search FIFO");
    Helper helper(executable); helper.hello(); helper.call("connect",fixture.root);
    poppy::ContentSearchOptions options; options.query = "needle";
    const auto search = [&](std::string exclusions = "") {
        auto message = contentSearchMessage(options); message["size"] = std::to_string(exclusions.size());
        return helper.call("searchContent", fixture.root, message, &exclusions);
    };
    const auto result = search(); const auto summary = contentSummaryFromMessage(result.metadata);
    check(summary.matches == 4 && result.entries.size() == 4 && summary.binary == 1 && !summary.errors, "Helper content search omitted files, entered ignored folders, or opened a FIFO");
    bool exact = false;
    for (const auto& entry : result.entries) { const auto match = contentMatchFromMessage(entry); if (match.relative == unusual.filename().string()) exact = true; }
    check(exact, "Helper search changed a backslash/newline filename");
    std::string exclusions = "A.cpp"; exclusions += '\0'; const auto dirty = search(exclusions);
    check(contentSummaryFromMessage(dirty.metadata).matches == 2, "Helper searched an excluded dirty buffer");
    options.resultLimit = 1; const auto limited = search();
    check(limited.entries.size() == 1 && contentSummaryFromMessage(limited.metadata).limited, "Helper result limit was not reported");
    // Cancel before the final upload frame: deterministic cancellation without
    // timing a large filesystem fixture, while ordinary requests stay usable.
    auto message = contentSearchMessage(options); message["size"] = "0"; message["op"] = "searchContent"; message["path"] = fixture.root.string();
    const auto pending = helper.request(message);
    helper.request({{"op","cancel"},{"target",std::to_string(pending)}});
    check(helper.call("readFile",fixture.root/"A.cpp").bytes == "needle\r\nNEEDLE\n", "Search blocked file/control requests");
    helper.frame(dataFrame(pending,0,true,{}));
    check(field(helper.wait(pending, false).metadata, "code") == "cancelled", "Helper did not cancel a queued search");
    check(helper.call("readFile",unusual).bytes == "needle", "Cancelled search broke the shared connection"); helper.eof();
}
void terminals(const std::string& executable) {
    Fixture fixture;
    struct Session { pid_t pid; int master; };
    auto start = [&](const std::string& token,const std::string& name) {
        const auto master = posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC);
        check(master >= 0 && !grantpt(master) && !unlockpt(master), "Cannot create terminal PTY");
        const std::string slave = ptsname(master);
        const auto child = fork(); check(child >= 0,"Cannot start terminal fixture");
        if (!child) { setsid(); const auto tty = open(slave.c_str(),O_RDWR); if (tty < 0 || ioctl(tty,TIOCSCTTY,0)) _exit(126); dup2(tty,0); dup2(tty,1); dup2(tty,2); close(tty); close(master); const auto file = fixture.root/name; const auto program = "sleep 60 & echo $! > \"$1\"; wait"; execl(executable.c_str(),executable.c_str(),"--terminal",fixture.root.c_str(),token.c_str(),"/bin/sh","-c",program,"fixture",file.c_str(),nullptr); _exit(127); }
        return Session{child,master};
    };
    const auto first = start("aaaaaaaa","one"), second = start("bbbbbbbb","two");
    const auto deadline = std::chrono::steady_clock::now()+std::chrono::seconds(3); while ((!fs::exists(fixture.root/"one") || !fs::exists(fixture.root/"two")) && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    check(fs::exists(fixture.root/"one") && fs::exists(fixture.root/"two"),"Terminal shell did not start in its Linux cwd");
    const auto one = static_cast<pid_t>(std::stol(disk(fixture.root/"one"))), two = static_cast<pid_t>(std::stol(disk(fixture.root/"two")));
    auto stop = [&](const char* token) { const auto child = fork(); if (!child) { execl(executable.c_str(),executable.c_str(),"--stop-terminal",token,nullptr); _exit(127); } int status; check(waitpid(child,&status,0) == child && WIFEXITED(status) && !WEXITSTATUS(status),"Terminal cleanup was not confirmed"); };
    stop("aaaaaaaa"); int status; waitpid(first.pid,&status,0); close(first.master); check(kill(one,0) < 0 && kill(two,0) == 0,"Stopping one terminal affected the other or left a child");
    stop("bbbbbbbb"); waitpid(second.pid,&status,0); close(second.master); check(kill(two,0) < 0,"Terminal descendant survived cleanup");
}
// The helper gives a plain login Bash OSC 133 marks: C when a command line
// runs, D;<status> at the next prompt, and no leftover variables for commands.
void bashShellIntegration(const std::string& executable) {
    if (!fs::exists("/bin/bash")) { std::cout << "Bash shell integration test skipped: /bin/bash is missing\n"; return; }
    Fixture fixture;
    write(fixture.root/".bash_profile", "PS1='$ '\nPROMPT_COMMAND=\"history -a; $PROMPT_COMMAND\"\n");
    const auto master = posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC);
    check(master >= 0 && !grantpt(master) && !unlockpt(master), "Cannot create shell integration PTY");
    const std::string slave = ptsname(master);
    const auto child = fork(); check(child >= 0, "Cannot start shell integration fixture");
    if (!child) {
        setsid(); const auto tty = open(slave.c_str(),O_RDWR); if (tty < 0 || ioctl(tty,TIOCSCTTY,0)) _exit(126);
        dup2(tty,0); dup2(tty,1); dup2(tty,2); close(tty); close(master); setenv("HOME", fixture.root.c_str(), 1); unsetenv("PROMPT_COMMAND");
        execl(executable.c_str(),executable.c_str(),"--terminal",fixture.root.c_str(),"cccccccc","/bin/bash","-l",nullptr); _exit(127);
    }
    const std::string input = "true\nfalse\n\necho variables:$(env | grep -c -e POPPY_SHELL -e PROMPT_COMMAND=)\nbash\necho nested:$(type -t __poppy_command_finished)\nexit\nexit\n";
    check(::write(master, input.data(), input.size()) == static_cast<ssize_t>(input.size()), "Cannot type into the shell integration fixture");
    std::string output; char buffer[4096];
    const auto deadline = std::chrono::steady_clock::now()+std::chrono::seconds(10);
    while (std::chrono::steady_clock::now() < deadline) {
        pollfd fd{master, POLLIN, 0}; if (poll(&fd, 1, 100) <= 0) continue;
        const auto count = read(master, buffer, sizeof(buffer)); if (count <= 0) break;
        output.append(buffer, static_cast<size_t>(count));
    }
    int status = 0; if (waitpid(child,&status,WNOHANG) != child) { kill(child,SIGKILL); waitpid(child,&status,0); }
    close(master);
    poppy::TerminalModel model(120, 40); bool succeeded = false, failed = false;
    for (char ch : output) {
        model.feed(std::string_view(&ch, 1));
        succeeded |= model.commandState() == poppy::ShellCommandState::Succeeded; failed |= model.commandState() == poppy::ShellCommandState::Failed;
    }
    const auto count = [&](std::string_view text) { size_t n = 0; for (auto p = output.find(text); p != output.npos; p = output.find(text, p + 1)) ++n; return n; };
    // true, false, echo, bash, the nested echo and exit, and exit run; the
    // empty line only redraws the prompt.
    check(count("\x1b]133;C\x07") == 7, "Bash did not mark each executed command line");
    check(output.find("nested:function") != output.npos, "A Bash started from the integrated shell was not integrated");
    check(output.find("\x1b]133;D;0\x07") != output.npos && output.find("\x1b]133;D;1\x07") != output.npos, "Bash did not report exit statuses");
    check(succeeded && failed, "The terminal model did not follow the Bash command marks");
    check(output.find("variables:0") != output.npos, "Shell integration variables leaked into commands");
}
}
int main(int argc,char** argv) {
    signal(SIGPIPE,SIG_IGN);
    try { check(argc == 2,"Expected helper executable argument"); const std::string executable = argv[1]; installation(executable); watching(executable); missingWatchDirectories(executable); watchFailureDetails(executable); watchLimitIdle(executable); creation(executable); batchedListings(executable); files(executable); largeFiles(executable); windowSaves(executable); moving(executable); copying(executable); explorerHistory(executable); repositories(executable); protocolFailures(executable); gitAndCancellation(executable); contentSearch(executable); terminals(executable); bashShellIntegration(executable); std::cout << "WSL helper integration tests passed\n"; }
    catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
