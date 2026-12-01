#pragma once

#include <cstddef>

namespace monkeybyte::chat_drain {

// The next atomic decision made by ChatController's driving-thread drain.
// Kept separate so queue boundaries are deterministic to test without GTK.
enum class Action {
    SubmitQueuedSend,
    RunPending,
    Rest,
};

struct Snapshot {
    bool error = false;
    bool turn_requested = false;
    std::size_t queued_sends = 0;
    std::size_t agent_sends = 0;
    std::size_t pending_steers = 0;
};

[[nodiscard]] constexpr Action choose(const Snapshot& s) noexcept {
    if (s.error) return Action::Rest;

    if (s.queued_sends > 0) return Action::SubmitQueuedSend;
    if (s.turn_requested || s.agent_sends > 0 || s.pending_steers > 0)
        return Action::RunPending;
    return Action::Rest;
}

} // namespace monkeybyte::chat_drain
