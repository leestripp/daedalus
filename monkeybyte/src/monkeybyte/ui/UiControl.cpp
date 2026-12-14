#include "monkeybyte/ui/UiControl.h"


#include <condition_variable>
#include <glibmm.h>
#include <thread>

namespace monkeybyte {

namespace {
// Set by mark_main_thread(); execute() uses it to avoid deadlocking when a
// command is invoked from the main thread itself (e.g. D-Bus actions).
std::thread::id g_main_thread;

bool on_main_thread() { return std::this_thread::get_id() == g_main_thread; }
} // namespace

void UiControl::mark_main_thread() { g_main_thread = std::this_thread::get_id(); }

UiControl& UiControl::instance() {
    static UiControl inst;
    return inst;
}

void UiControl::register_command(std::string name, std::string description,
                                 Handler handler, bool requires_main_thread) {
    std::lock_guard lock(mutex_);
    commands_[std::move(name)] = Command{std::move(description),
                                         std::move(handler),
                                         requires_main_thread, {}};
}

void UiControl::register_approved_command(std::string name,
                                          std::string description,
                                          Handler handler,
                                          ApprovalHandler approval) {
    std::lock_guard lock(mutex_);
    commands_[std::move(name)] = Command{std::move(description),
                                         std::move(handler), true,
                                         std::move(approval)};
}

std::vector<std::string> UiControl::list_commands() const {
    std::lock_guard lock(mutex_);
    std::vector<std::string> out;
    for (const auto& [name, _] : commands_) out.push_back(name);
    return out;
}

std::string UiControl::describe(const std::string& name) const {
    std::lock_guard lock(mutex_);
    const auto it = commands_.find(name);
    return it != commands_.end() ? it->second.description : "";
}

nlohmann::json UiControl::execute(const std::string& name,
                                  const nlohmann::json& args, std::stop_token stop) {
    Handler handler;
    ApprovalHandler approval;
    bool requires_main_thread = true;
    {
        std::lock_guard lock(mutex_);
        const auto it = commands_.find(name);
        if (it == commands_.end())
            return {{"error", "unknown command: " + name}};
        handler = it->second.handler;
        approval = it->second.approval;
        requires_main_thread = it->second.requires_main_thread;
    }

    // Approval belongs on the caller's worker, not the GTK main thread. The
    // approval callback can therefore post a modal dialog to GTK and wait for
    // its answer without deadlocking the main loop. UiControl owns no cache:
    // the approval callback applies the host's auto-approve/cache policy.
    if (approval) {
        if (on_main_thread())
            return {{"error", "approved command requires an agent or HTTP worker caller: " + name},
                    {"denied", true}};
        try {
            if (!approval(args))
                return {{"error", "command denied by user: " + name},
                        {"denied", true}};
        } catch (const std::exception& e) {
            return {{"error", std::string("approval failed: ") + e.what()},
                    {"denied", true}};
        }
    }

    // Thread-safe read-only commands (cached snapshots) must not wait behind
    // GTK frames: a 3k-row restore can legitimately keep the main loop busy
    // while the control plane should still answer polls immediately.
    if (!requires_main_thread) {
        try {
            return handler(args);
        } catch (const std::exception& e) {
            return {{"error", e.what()}};
        }
    }

    // Already on the main thread (e.g. D-Bus action): run directly —
    // posting to idle and blocking here would deadlock the main loop.
    if (on_main_thread()) {
        try {
            return handler(args);
        } catch (const std::exception& e) {
            return {{"error", e.what()}};
        }
    }

    // Marshal onto the GTK main loop and wait for the result.
    struct Gate {
        std::mutex mutex;
        std::condition_variable_any cv;
        bool done = false;
        nlohmann::json result;
    };
    auto gate = std::make_shared<Gate>();
    Glib::signal_idle().connect_once([gate, handler = std::move(handler), args, stop] {
        if (stop.stop_requested()) return;
        nlohmann::json result;
        try {
            result = handler(args);
        } catch (const std::exception& e) {
            result = {{"error", e.what()}};
        }
        {
            std::lock_guard lock(gate->mutex);
            gate->result = std::move(result);
            gate->done = true;
        }
        gate->cv.notify_all();
    });
    std::unique_lock lock(gate->mutex);
    // §Router (2026-12-14): GTK may be joining the driver during
    // workspace teardown. Never wait for that same GTK thread on Stop.
    if (!gate->cv.wait(lock, stop, [&] { return gate->done; }))
        return {{"error", "Desktop request cancelled"}};
    return gate->result;
}

} // namespace monkeybyte
