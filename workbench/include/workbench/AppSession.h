#pragma once
#include <expected>
#include <functional>
#include <memory>
#include <nlohmann/json.hpp>
#include <string>
#include <string_view>

namespace workbench {
// One owner drives open/turn. Controls may be posted from the UI thread.
// All callbacks run on the driver except pending (reader thread).
class AppSession {
  public:
    using Json = nlohmann::json;
    using Result = std::expected<Json, std::string>;
    struct Callbacks {
        std::function<void(const std::string &, const Json &)> event;
        std::function<bool(const std::string &)> approve;
        std::function<void()> pending;
        std::function<bool()> interrupted;
        std::function<Json(const std::string &, const Json &)> host_tool;
    };
    explicit AppSession(Callbacks callbacks);
    ~AppSession();
    Result open(bool codex, Json params);
    // Desktop may recover an unpersisted Codex ID before sending any prompt.
    Result open_cli(std::string_view id, Json params, bool recover_missing_codex = false);
    Result turn(std::string text, bool compress = false, const std::string &effort = {},
                std::function<void()> on_active = {}, bool review = false);
    // Owner thread only, between turns. Reopen on the returned branch ID.
    Result fork_thread();
    Result list_skills();
    Result goal(std::string command);
    void interrupt();
    void refresh_goals();
    bool steer(std::string text);
    static Result models(bool codex, Json* limits = nullptr);
    static Result icarus_request(std::string method, Json params);
    static Result catalog(std::string_view id, const std::string &workspace, Json* limits = nullptr);
    static Result read_codex_thread(const std::string &id, const std::string &workspace);

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace workbench
