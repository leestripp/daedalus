#include "monkeybyte/backend/AgentHistoryLoader.h"


#include <workbench/AppSession.h>
#include "ChatMedia.h"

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
                                 Callback callback, std::string thread_id, std::string engine, bool show_viewed) {
    const auto generation =
        state_->generation.fetch_add(1, std::memory_order_acq_rel) + 1;
    try {
        std::thread(
            [state = state_, generation, workspace, thread_id, engine, show_viewed,
             callback = std::move(callback)]() mutable {
                Snapshot snapshot;
                std::string error;
                try {
                    if (engine == "icarus" || thread_id.empty()) {
                        auto history = workbench::AppSession::icarus_request("icarus/history",{{"cwd",workspace.string()}, {"branch", thread_id}});
                        if (!history) error = history.error();
                        else for (auto &row : history->at("entries"))
                            snapshot.push_back({row.at("role"),row.at("content"),row.at("source"),row.at("received_at")});
                    } else if (engine == "kimi" || engine == "opencode") {
                        workbench::AppSession::Callbacks callbacks{};
                        callbacks.event = [&](const std::string& name, const nlohmann::json& row) {
                            if (name != "history/message") return;
                            auto role = row.at("role").get<std::string>();
                            if (snapshot.empty() || snapshot.back().role != role || (engine == "opencode" && role == "user"))
                                snapshot.push_back({role, {}, role == "user" ? "user" : engine, {}});
                            snapshot.back().content += row.at("text").get<std::string>();
                        };
                        workbench::AppSession session(std::move(callbacks));
                        auto history = session.open_cli(engine, {{"cwd", std::filesystem::canonical(workspace).string()},
                                                                 {"threadId", thread_id}, {"historyOnly", true}});
                        if (!history) error = history.error();
                    } else {
                        auto history = workbench::AppSession::read_codex_thread(thread_id,workspace.string());
                        if (!history) error = history.error();
                        else for (const auto& turn : history->at("turns")) {
                            for (const auto& item : turn.at("items")) {
                                const auto type = item.value("type","");
                                if (auto preview = media::completed(workspace,item,show_viewed);
                                    !preview.empty())
                                    snapshot.push_back({"assistant",std::move(preview),"codex",{}});
                                if (type == "agentMessage" || type == "plan")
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
