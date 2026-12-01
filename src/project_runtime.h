#pragma once
#include "render.h"
#include "session.h"
#include "ai_status_win.h"
#include "navigation_history.h"
#include <memory>
#include <optional>

namespace poppy {
class ShutdownProgress;
class StatusBar;
// A retained project surface owns its models, controls and independent workers.
// Hiding the surface never tears down sessions or rebuilds the tree.
class ProjectRuntime {
public:
    explicit ProjectRuntime(StatusBar& statusBar);
    ~ProjectRuntime();
    void create(HWND parent, HINSTANCE instance, AiEventQueue* hooks);
    void initialize(const ResourceId& path, const ProjectSession& state, bool saved);
    void activate(bool active);
    // Records the focused control so activation can return to it.
    void rememberFocus();
    void shutdown(ShutdownProgress* progress = nullptr, bool preserveTerminals = false);
    // Call only after every project has stopped using shared WSL connections.
    void disconnect(ShutdownProgress* progress = nullptr);
    bool canClose();
    void revalidate();
    // Checks whether a connected WSL project's folder still exists on a worker.
    // Returns false without calling done when nothing was queued; done receives
    // an empty value when the check failed.
    bool checkRoot(std::function<void(std::optional<bool>)> done);
    void setDpi(UINT dpi);
    void poll();
    bool animateAiStatus(bool present = false);
    bool key(const MSG& message);
    bool terminalInput(HWND window) const;
    ProjectSession snapshot();
    AiSummary summary() const;
    // Pending files shown on the Source Control badge.
    size_t gitChanges() const;
    std::wstring description() const;
    bool apply(const AiEvent& event);
    void focusAttention();
    bool canNavigate(const NavigationTarget& target) const;
    void navigate(const NavigationTarget& target);
    size_t documentBytes() const;
    void releaseDocument();
    HWND window() const;
    bool ready() const;
    bool hasUnsaved() const;
    std::wstring connectionDescription() const;
    std::function<void(const fs::path&)> openFolder;
    std::function<void()> chooseProject;
    std::function<void(const ResourceId&)> resolved;
    std::function<void()> changed;
    std::function<void(NavigationTarget)> activated;
    std::function<void(const std::string&, const std::wstring&, const std::wstring&)> error;
private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};
}
