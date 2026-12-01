#pragma once
#include "win.h"
#include "resource.h"
#include "file_search.h"
#include "content_search.h"
#include "git_repositories.h"
#include "limit_status.h"
#include "file_tail.h"
#include <memory>

namespace poppy {
struct ProviderEntry { ResourceId path; bool directory = false, reparse = false, unsupported = false; std::wstring label; };
struct ProviderListing { std::vector<ProviderEntry> entries; std::wstring error; bool truncated = false; };
struct ProviderFile {
    std::string bytes, version; std::wstring error;
    bool tail = false;
    uint64_t offset = 0, fileBytes = 0, endOffset = 0, chunkLines = unknownLines;
};
struct ProviderLineScan { FileLineScan scan; std::wstring error; };
struct ProviderSave { std::string version; std::wstring error; };
enum class ConnectionState { Disconnected, Connecting, Ready, Unavailable };
struct ProviderChanges {
    bool changed = false, files = false, allContent = false, watchLimited = false;
    std::vector<ResourceId> contentPaths;
};

// I/O methods run on the existing workers. The UI polls state and drains
// coalesced changes without performing filesystem I/O.
class ProjectProvider {
public:
    virtual ~ProjectProvider() = default;
    virtual ResourceId connect(const ResourceId& root) = 0;
    // Deletion checks must report inaccessible contents instead of hiding them.
    virtual ProviderListing listDirectory(const ResourceId& path, bool requireAccess = false) = 0;
    virtual ProviderFile readFile(const ResourceId& path, FileReadMode mode = FileReadMode::Full, uint64_t offset = 0) = 0;
    // Counts newlines from a chunk-aligned offset for files up to maxLineIndexBytes.
    virtual ProviderLineScan scanLines(const ResourceId&, uint64_t, const std::function<bool()>&) { return {{}, L"Line counting is unavailable."}; }
    virtual ProviderSave saveFile(const ResourceId& path, const std::string& bytes, const std::string& version, const std::string& baseline) = 0;
    // Saves a large file's edited window by writing a copy of the file with
    // the window replaced, then replacing the file. version is the one read
    // with the window; the result's version is the saved file's.
    virtual ProviderSave spliceFile(const ResourceId&, const FileSplice&, const std::string&) { return {{}, L"Saving part of a large file is unavailable."}; }
    // Publish a new file only after writing it completely; never replace a name.
    virtual std::wstring createFile(const ResourceId& path, const std::string& bytes) = 0;
    // Intermediate components may reuse an existing directory, never a link.
    virtual std::wstring createDirectory(const ResourceId& path, bool allowExisting = false, bool* created = nullptr) = 0;
    virtual std::wstring renameResource(const ResourceId& source, const ResourceId& destination) = 0;
    virtual std::wstring copyResource(const ResourceId& source, const ResourceId& destination) = 0;
    // Only used for abandoned, app-owned Undo backups. Never follow links.
    virtual std::wstring removeResource(const ResourceId& path) = 0;
    virtual FileIndex indexFiles(const ResourceId& root, const std::function<bool()>& cancelled) = 0;
    virtual ContentSearchSummary searchContent(const ResourceId& root, const ContentSearchOptions& options,
        const ContentPublish& publish, const std::function<bool()>& cancelled) = 0;
    virtual ProcessResult git(const std::vector<std::wstring>& args, const ResourceId& directory, const std::atomic<bool>* cancelled) = 0;
    virtual GitRepositoryScan gitRepositories(const ResourceId& root, const std::function<bool()>& cancelled) = 0;
    // True or false when known; empty when the check itself failed, such as while disconnected.
    virtual std::optional<bool> directoryExists(const ResourceId&) { return std::nullopt; }
    virtual ConnectionState state() const { return ConnectionState::Ready; }
    virtual std::wstring error() const { return {}; }
    virtual uint64_t revision() const { return 0; }
    virtual ProviderChanges takeChanges() { return {}; }
    virtual std::optional<WatchUsage> watchUsage() const { return {}; }
    virtual void reconnect() {}
    virtual void disconnect() {}
    virtual void expectIdentity(std::string) {}
    virtual std::string identity() const { return {}; }
    virtual std::vector<std::wstring> terminalCommand(const ResourceId&, const std::string&, const std::wstring& = {}) const { return {}; }
    virtual std::vector<std::wstring> terminalEventsCommand() const { return {}; }
    virtual std::vector<std::wstring> terminalStopCommand(const std::string&) const { return {}; }
    virtual bool stopTerminal(const std::string&) const { return true; }
};
std::shared_ptr<ProjectProvider> createProjectProvider(const ResourceId& root);
struct WslEventLaunch { std::vector<std::wstring> command; std::string input; };
// Standalone relay for PowerShell -> plain wsl, using the default distribution.
WslEventLaunch defaultWslTerminalEvents();
std::vector<std::string> installedWslDistributions();
std::wstring wslExecutable();
std::filesystem::path windowsProcessDirectory();
}
