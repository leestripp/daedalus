#pragma once

#include <workbench/types/HistoryEntry.h>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace monkeybyte {

// UI-independent, worker-thread session-history loader. It owns no GTK state
// and never constructs a live Agent. Completion receives a sanitized snapshot
// on the loader worker (or synchronously if the worker cannot be started).
// Consumers marshal that result to their UI thread. cancel() invalidates
// pending completions; the panel additionally generation-guards its GTK idle
// callback so an already-dispatched completion cannot cross workspaces.
class AgentHistoryLoader {
public:
    using Snapshot = std::vector<workbench::HistoryEntry>;
    using Callback =
        std::function<void(Snapshot snapshot, std::string error)>;

    AgentHistoryLoader();
    ~AgentHistoryLoader();

    AgentHistoryLoader(const AgentHistoryLoader&) = delete;
    AgentHistoryLoader& operator=(const AgentHistoryLoader&) = delete;

    void restore(const std::filesystem::path& workspace, Callback callback,
                 std::string thread_id = {}, std::string engine = "codex",
                 bool show_viewed = false);
    void cancel();

private:
    struct State {
        std::atomic<std::uint64_t> generation{0};
        std::atomic<bool> alive{true};
    };
    std::shared_ptr<State> state_;
};

} // namespace monkeybyte
