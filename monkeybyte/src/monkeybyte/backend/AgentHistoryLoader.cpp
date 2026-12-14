#include "monkeybyte/backend/AgentHistoryLoader.h"

#include <daedalus/Agent.h>
#include <daedalus/AppSession.h>

#include <exception>
#include <thread>
#include <utility>

namespace monkeybyte {

AgentHistoryLoader::AgentHistoryLoader() : state_(std::make_shared<State>()) {}

AgentHistoryLoader::~AgentHistoryLoader() {
    state_->alive.store(false, std::memory_order_release);
    state_->generation.fetch_add(1, std::memory_order_acq_rel);
}

void AgentHistoryLoader::restore(const std::filesystem::path& workspace,
                                 Callback callback, std::string codex_thread) {
    const auto generation =
        state_->generation.fetch_add(1, std::memory_order_acq_rel) + 1;
    try {
        std::thread(
            [state = state_, generation, workspace, codex_thread,
             callback = std::move(callback)]() mutable {
                Snapshot snapshot;
                std::string error;
                try {
                    if (codex_thread.empty()) {
                        snapshot = daedalus::Agent::read_history_snapshot(workspace);
                    } else {
                        auto history = daedalus::AppSession::read_codex_thread(codex_thread,workspace.string());
                        if (!history) error = history.error();
                        else for (const auto& turn : history->at("turns")) {
                            for (const auto& item : turn.at("items")) {
                                const auto type = item.value("type","");
                                if (type == "agentMessage")
                                    snapshot.push_back({"assistant",item.value("text",""),"codex",{}});
                                if (type == "userMessage") {
                                    std::string text;
                                    for (const auto& part : item.at("content"))
                                        if (part.value("type","") == "text") text += part.value("text","");
                                    if (!text.empty()) snapshot.push_back({"user",text,"user",{}});
                                }
                            }
                        }
                    }
                } catch (const std::exception& e) {
                    error = e.what();
                }
                if (!state->alive.load(std::memory_order_acquire) ||
                    state->generation.load(std::memory_order_acquire) != generation) {
                    return;
                }
                callback(std::move(snapshot), std::move(error));
            })
            .detach();
    } catch (const std::system_error& e) {
        callback({}, std::string("could not start history worker: ") + e.what());
    }
}

void AgentHistoryLoader::cancel() {
    state_->generation.fetch_add(1, std::memory_order_acq_rel);
}

} // namespace monkeybyte
