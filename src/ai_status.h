#pragma once
#include <array>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include "shell_command.h"

namespace poppy {
enum class AiState { Idle, Running, Waiting, WaitingForInput, WaitingForApproval, Paused, Completed, Failed, Unknown, Count };
struct AiEvent {
    std::string sessionId;
    std::optional<AiState> state;
    bool onlyIfActive = false;
    std::optional<std::string> activity;
};
// Bounded in-process delivery from pipe readers to the UI. IDs live only as
// long as their owning terminal; removing one also drops its queued events.
class AiEventQueue {
public:
    explicit AiEventQueue(std::function<void()> notify = {}) : notify_(std::move(notify)) {}
    void add(const std::string& id);
    void remove(const std::string& id);
    bool publish(const std::string& id, bool activity, std::string_view body);
    std::vector<AiEvent> drain();
private:
    std::function<void()> notify_;
    std::mutex mutex_;
    std::set<std::string> ids_;
    std::deque<AiEvent> events_;
};
enum class AiSource { None, Hook, Process };
enum class AiConfidence { Unknown, Confirmed };
struct AiStatus {
    AiState state = AiState::Idle;
    AiSource source = AiSource::None;
    AiConfidence confidence = AiConfidence::Unknown;
    bool hookObserved = false;
    bool detected = false, unread = false;
    std::string activity;
    uint64_t changedAt = 0;
    // Last accepted hook event, including ones that repeat the current state.
    uint64_t observedAt = 0;
    bool apply(const AiEvent& event, uint64_t now, bool visible);
    void acknowledge() { unread = false; }
    // Seeds the state saved before a restart so the host's replay of the same
    // state does not count as a new, unseen turn.
    void restore(AiState saved, bool savedUnread) {
        if (saved == AiState::Unknown || saved == AiState::Count) return;
        state = saved; detected = saved != AiState::Idle; unread = detected && savedUnread;
    }
};
struct AiSummary {
    AiState state = AiState::Idle;
    bool unread = false;
    // Terminals whose finished or waiting turn has not been seen yet.
    size_t unreadCount = 0;
    std::string activity;
    std::array<size_t, static_cast<size_t>(AiState::Count)> counts{};
};
AiSummary summarizeAi(const std::vector<AiStatus>& terminals);
struct ShellCommandStatus {
    ShellCommandState state = ShellCommandState::None;
    // 0 for a state replayed on reattach, so a restored AI state takes precedence.
    uint64_t changedAt = 0;
};
// The tab icon shows whichever was reported last: the AI running inside a
// shell command, or a shell command that started or finished after it.
AiState terminalIndicator(const AiStatus& ai, const ShellCommandStatus& shell);
// An AI CLI runs as a shell command, so once the shell is back at a prompt a
// running or waiting AI state is left over from a CLI that exited without its
// final hook (an interrupt, or a host replaying it after a restart).
bool staleAi(const AiStatus& ai, const ShellCommandStatus& shell);
const char* aiStateName(AiState state);
bool validNotificationId(std::string_view id);
// Strict, bounded Poppy status JSON. No inference from activity text or silence.
std::optional<AiEvent> parseAiEvent(std::string_view id, bool activityOnly, std::string_view body);
std::string jsonString(std::string_view text);
}
