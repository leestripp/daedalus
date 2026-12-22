// SPDX-License-Identifier: BSL-1.0
#include "KimiServer.h"
#include <algorithm>
#include <chrono>
#include <curl/curl.h>
#include <fcntl.h>
#include <fstream>
#include <map>
#include <numeric>
#include <spawn.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

namespace workbench {
using namespace std::chrono_literals;
namespace fs = std::filesystem;
namespace {
std::string get_env(const char *key) {
    const char *p = std::getenv(key);
    return p ? p : "";
}
bool identifier(const std::string &s) {
    return !s.empty() && s.size() < 256 &&
           s.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-") ==
               std::string::npos;
}
long long latest_ordinal(const nlohmann::json& turns) {
    return std::accumulate(turns.begin(), turns.end(), -1LL, [](long long latest, const nlohmann::json& t) {
        return std::max(latest, t.at("ordinal").get<long long>());
    });
}
std::string prompt_id() {
    return "mb-" + std::to_string(getpid()) + "-" +
           std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
}
size_t receive(char *data, size_t size, size_t count, void *ctx) noexcept {
    auto &out = *static_cast<std::string *>(ctx);
    if (out.size() + size * count > 32 * 1024 * 1024)
        return 0;
    try {
        out.append(data, size * count);
    } catch (...) {
        return 0;
    }
    return size * count;
}
} // namespace

KimiServer::~KimiServer() {
    if (pid > 0) {
        kill(pid, SIGTERM);
        for (int i = 0; i < 100; ++i) {
            auto r = waitpid(pid, nullptr, WNOHANG);
            if (r == pid || (r < 0 && errno == ECHILD)) {
                pid = -1;
                break;
            }
            std::this_thread::sleep_for(20ms);
        }
        if (pid > 0) {
            kill(pid, SIGKILL);
            while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {
            }
        }
    }
    if (output >= 0)
        close(output);
    std::error_code ec;
    if (!home.empty())
        fs::remove_all(home, ec); // symlinks are unlinked, never traversed
}

AppSession::Result KimiServer::start(const std::string &command, const std::string &relay) {
    if (pid > 0)
        return std::unexpected("Kimi already running");
    std::vector<char *> env;
    std::string override_home;
    if (!relay.empty()) {
        // KAP reads mcp.json at server startup. Isolate that file without
        // copying login secrets or leaving a workspace-specific socket in user settings.
        fs::path user = get_env("KIMI_CODE_HOME");
        if (user.empty())
            user = fs::path(get_env("HOME")) / ".kimi-code";
        if (!user.is_absolute())
            return std::unexpected("Kimi home must be absolute");
        char tmp[] = "/tmp/monkeybyte-kap-XXXXXX";
        if (!mkdtemp(tmp))
            return std::unexpected("Cannot isolate Kimi MCP configuration");
        home = tmp;
        std::error_code ec;
        for (auto name : {"database", "sessions", "locks", "file-history", "workspace-trust"}) {
            fs::create_directories(user / name, ec);
            if (ec)
                return std::unexpected("Cannot prepare Kimi session storage");
        }
        for (auto name : {"config.toml", "credentials", "oauth", "region", "device_id", "skills", "plugins",
                          "agents", "database", "sessions", "locks", "file-history", "workspace-trust"}) {
            if (fs::exists(user / name, ec)) {
                fs::create_symlink(user / name, home / name, ec);
                if (ec)
                    return std::unexpected("Cannot share Kimi profile");
            }
        }
        Json config = {{"mcpServers",
                        {{"monkeybyte",
                          {{"command", relay},
                           {"args", Json::array({"--desktop-mcp", desktop.path})},
                           {"deferred", false}}}}}};
        std::ofstream file(home / "mcp.json");
        file << config.dump();
        file.close();
        if (!file)
            return std::unexpected("Cannot write Kimi MCP configuration");
        override_home = "KIMI_CODE_HOME=" + home.string();
        for (auto p = environ; *p; ++p)
            if (!std::string_view(*p).starts_with("KIMI_CODE_HOME="))
                env.push_back(*p);
        env.push_back(override_home.data());
        env.push_back(nullptr);
    }
    int pipefd[2];
    if (pipe2(pipefd, O_CLOEXEC))
        return std::unexpected("Cannot create Kimi startup pipe");
    output = pipefd[0];
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_addopen(&actions, 0, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_adddup2(&actions, pipefd[1], 1);
    posix_spawn_file_actions_addclosefrom_np(&actions, 3);
    std::string args[] = {command, "web", "--json", "--host", "127.0.0.1", "--port", "0"};
    std::vector<char *> argv;
    for (auto &s : args)
        argv.push_back(s.data());
    argv.push_back(nullptr);
    auto rc = posix_spawnp(&pid, command.c_str(), &actions, nullptr, argv.data(),
                           env.empty() ? environ : env.data());
    posix_spawn_file_actions_destroy(&actions);
    close(pipefd[1]);
    if (rc) {
        pid = -1;
        return std::unexpected("Cannot launch kimi web --json");
    }
    std::string line;
    auto deadline = std::chrono::steady_clock::now() + 20s;
    while (line.size() < 16384 && std::chrono::steady_clock::now() < deadline) {
        if (cb.interrupted && cb.interrupted())
            return std::unexpected("Cancelled during Kimi startup");
        desktop.pump(cb, false);
        pollfd f{output, POLLIN, 0};
        if (poll(&f, 1, 50) <= 0)
            continue;
        char buf[1024];
        auto n = read(output, buf, sizeof buf);
        if (n <= 0)
            break;
        line.append(buf, n);
        auto end = line.find('\n');
        if (end == std::string::npos)
            continue;
        auto hello = Json::parse(line.substr(0, end), nullptr, false);
        if (!hello.is_object())
            break;
        origin = hello.value("origin", "");
        token = hello.value("token", "");
        constexpr std::string_view prefix = "http://127.0.0.1:";
        if (!origin.starts_with(prefix) || origin.size() <= prefix.size() ||
            origin.size() > prefix.size() + 5 ||
            origin.find_first_not_of("0123456789", prefix.size()) != std::string::npos || token.empty() ||
            token.find_first_of("\r\n\0", 0, 3) != std::string::npos ||
            !hello.value("kimi_agent_protocol_version", "").starts_with("1."))
            break;
        return Json::object();
    }
    return std::unexpected("Invalid Kimi startup response. Install Kimi Code with KAP 1.x support.");
}

AppSession::Result KimiServer::request(const std::string &path, const Json &body) {
    std::string url = origin + "/api/v1" + path, payload, response;
    std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(), curl_easy_cleanup);
    std::unique_ptr<CURLM, decltype(&curl_multi_cleanup)> multi(curl_multi_init(), curl_multi_cleanup);
    if (!curl || !multi)
        return std::unexpected("Cannot initialize Kimi client");
    auto *h = curl.get();
    curl_slist *raw = curl_slist_append(nullptr, ("Authorization: Bearer " + token).c_str());
    std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> headers(raw, curl_slist_free_all);
    if (!raw || !curl_slist_append(raw, "Content-Type: application/json"))
        return std::unexpected("Cannot prepare Kimi request");
    curl_easy_setopt(h, CURLOPT_URL, url.c_str());
    curl_easy_setopt(h, CURLOPT_PROXY, "");
    curl_easy_setopt(h, CURLOPT_HTTPHEADER, headers.get());
    curl_easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(h, CURLOPT_TIMEOUT, path == "/oauth/usage" ? 2L : 30L);
    curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, receive);
    curl_easy_setopt(h, CURLOPT_WRITEDATA, &response);
    if (!body.is_null()) {
        payload = body.dump();
        curl_easy_setopt(h, CURLOPT_POSTFIELDS, payload.c_str());
    }
    auto *m = multi.get();
    if (curl_multi_add_handle(m, h) != CURLM_OK)
        return std::unexpected("Kimi transport unavailable");
    int left = 1;
    while (left) {
        desktop.pump(cb, running && !(cb.interrupted && cb.interrupted()));
        if (curl_multi_perform(m, &left) != CURLM_OK)
            break;
        if (left)
            curl_multi_poll(m, nullptr, 0, 30, nullptr);
    }
    int pending = 0;
    auto *done = curl_multi_info_read(m, &pending);
    bool ok = done && done->msg == CURLMSG_DONE && done->data.result == CURLE_OK;
    curl_multi_remove_handle(m, h);
    if (!ok)
        return std::unexpected("Kimi server disconnected or timed out");
    auto result = Json::parse(response, nullptr, false);
    if (!result.is_object() || result.value("code", -1) != 0 || !result.contains("data")) {
        auto message =
            result.is_object() ? result.value("msg", "Invalid Kimi response") : "Invalid Kimi response";
        return std::unexpected("Kimi: " + message.substr(0, 300));
    }
    return std::move(result["data"]);
}

KimiServer::Json KimiServer::limits() {
    try {
        auto result = request("/oauth/usage");
        if (result && result->value("kind", "") == "ok")
            return result->at("quota").at("usages");
    } catch (const Json::exception&) {
        // Optional provider data must never prevent discovery or completion.
    }
    return nullptr;
}

void KimiServer::report_limits() {
    if (!cb.event) return;
    auto quota = limits();
    if (quota.is_object()) cb.event("kimi/limits", quota);
}

AppSession::Result KimiServer::catalog() {
    auto models = request("/models");
    if (!models)
        return models;
    auto config = request("/config");
    if (!config)
        return config;
    auto selected = config->value("default_model", "");
    Json rows = Json::array();
    for (const auto &row : models->at("items")) {
        auto key = row.at("model").get<std::string>();
        rows.push_back({{"id", key},
                        {"label", key},
                        {"default", key == selected},
                        {"levels", row.value("support_efforts", Json::array())}});
    }
    return rows;
}

AppSession::Result KimiServer::turns(long long after) {
    Json result = Json::array();
    long long before = -1;
    for (;;) {
        auto page = request(
            base + "/agents/main/turns?page_size=" + (after < 0 ? std::string("100") : std::string("5")) +
            (before < 0 ? "" : "&before_ordinal=" + std::to_string(before)));
        if (!page)
            return page;
        long long first = -1;
        for (auto &t : page->at("turns")) {
            auto n = t.at("ordinal").get<long long>();
            if (first < 0 || n < first)
                first = n;
            if (n > after)
                result.push_back(std::move(t));
        }
        if (!page->value("has_more", false) || first <= after + 1)
            break;
        if (before >= 0 && first >= before)
            return std::unexpected("Invalid Kimi history cursor");
        before = first;
    }
    std::sort(result.begin(), result.end(),
              [](const auto &a, const auto &b) { return a.at("ordinal") < b.at("ordinal"); });
    return result;
}

AppSession::Result KimiServer::open(const Json &params) {
    std::error_code ec;
    auto cwd = fs::canonical(params.at("cwd").get<std::string>(), ec);
    if (ec || !fs::is_directory(cwd, ec))
        return std::unexpected("Invalid Kimi workspace");
    const auto mode = params.value("permissionMode", "manual");
    Json config = {{"permission_mode", mode == "auto" || mode == "yolo" ? mode : "manual"}};
    for (auto key : {"model", "thinking"})
        if (!params.value(key, "").empty())
            config[key] = params.at(key);
    session = params.value("threadId", "");
    if (params.value("historyOnly", false) && session.empty())
        return std::unexpected("Missing Kimi history session");
    if (session.empty()) {
        auto created = request("/sessions", {{"workspace_root", cwd.string()}, {"agent_config", config}});
        if (!created)
            return created;
        session = created->at("id");
    }
    if (!identifier(session))
        return std::unexpected("Invalid Kimi session ID");
    base = "/sessions/" + session;
    auto current = request(base);
    if (!current)
        return current;
    if (current->value("id", "") != session || !fs::equivalent(current->value("cwd", ""), cwd, ec))
        return std::unexpected("Kimi conversation belongs to a different workspace");
    if (params.value("historyOnly", false)) {
        auto history = turns(-1);
        if (!history)
            return history;
        for (const auto &t : *history)
            for (const auto &i : t.at("items")) {
                const auto type = i.value("type", "");
                if (cb.event && (type == "user_message" || type == "assistant_message"))
                    cb.event("history/message", {{"role", type == "user_message" ? "user" : "assistant"},
                                                 {"text", i.value("text", "")}});
            }
    } else if (params.contains("threadId")) {
        if (current->value("activity", "") != "idle")
            return std::unexpected("Kimi session already active");
        // A profile patch preserves omitted values. Resolve the CLI default
        // explicitly when switching back from a user-selected model or effort.
        if (!config.contains("model")) {
            auto settings = request("/config");
            if (!settings)
                return settings;
            auto selected = settings->value("default_model", "");
            if (!selected.empty())
                config["model"] = selected;
        }
        if (!config.contains("thinking") && config.contains("model")) {
            auto models = request("/models");
            if (!models)
                return models;
            for (const auto &m : models->at("items")) {
                if (m.at("model") == config.at("model") && m.contains("default_effort") &&
                    m.at("default_effort").is_string())
                    config["thinking"] = m.at("default_effort");
            }
        }
        auto updated = request(base + "/profile", {{"agent_config", config}});
        if (!updated)
            return updated;
    }
    return Json{{"thread", {{"id", session}}}};
}

// §Goals 2026-12-21. KAP 1.x intentionally omits goals from REST metadata.
// Subscribe to the main agent and read its authoritative snapshot. Never
// infer successful completion from a missing objective or an idle session.
AppSession::Result KimiServer::goal(const std::string& action, const Json& desired) {
    if (!action.empty()) {
        Json config = Json::object();
        if (action == "create" || action == "edit")
            config["goal_objective"] = desired.at("objective");
        if (action == "edit" || action == "pause" || action == "resume")
            config["goal_control"] = action;
        else if (action == "clear" || action == "cancel")
            config["goal_control"] = "cancel";
        else if (action != "create")
            return std::unexpected("This Kimi control is unavailable");
        if (action == "resume") {
            auto last = request(base + "/agents/main/turns?page_size=1");
            if (!last)
                return last;
            goal_cursor = latest_ordinal(last->at("turns"));
        }
        auto result = request(base + "/profile", {{"agent_config", config}});
        if (!result)
            return std::unexpected(result.error());
    }
#if LIBCURL_VERSION_NUM >= 0x075600
    auto url = "ws" + origin.substr(4) + "/api/v1/ws";
    std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> headers(
        curl_slist_append(nullptr, ("Authorization: Bearer " + token).c_str()), curl_slist_free_all);
    std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> client(curl_easy_init(), curl_easy_cleanup);
    if (!client || !headers)
        return std::unexpected("Cannot initialize Kimi events");
    auto* h = client.get();
    curl_easy_setopt(h, CURLOPT_URL, url.c_str());
    curl_easy_setopt(h, CURLOPT_PROXY, "");
    curl_easy_setopt(h, CURLOPT_HTTPHEADER, headers.get());
    curl_easy_setopt(h, CURLOPT_CONNECT_ONLY, 2L);
    curl_easy_setopt(h, CURLOPT_TIMEOUT_MS, 3000L);
    curl_easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
    if (curl_easy_perform(h) != CURLE_OK)
        return std::unexpected("Kimi goal events unavailable");
    auto msg = Json{{"type", "subscribe"}, {"request_id", prompt_id()}, {"session_id", session}}.dump();
    size_t sent = 0;
    if (curl_ws_send(h, msg.data(), msg.size(), &sent, 0, CURLWS_TEXT) != CURLE_OK || sent != msg.size())
        return std::unexpected("Kimi goal subscription failed");
    auto until = std::chrono::steady_clock::now() + 3s;
    std::string buffer;
    while (std::chrono::steady_clock::now() < until) {
        char bytes[8192];
        size_t n = 0;
        const curl_ws_frame* meta = nullptr;
        auto rc = curl_ws_recv(h, bytes, sizeof(bytes), &n, &meta);
        if (rc == CURLE_AGAIN) {
            std::this_thread::sleep_for(10ms);
            continue;
        }
        if (rc != CURLE_OK || !meta || (meta->flags & CURLWS_CLOSE))
            break;
        if (!(meta->flags & (CURLWS_TEXT | CURLWS_CONT)))
            continue;
        buffer.append(bytes, n);
        if (buffer.size() > 4 * 1024 * 1024)
            break;
        if (meta->bytesleft || (meta->flags & CURLWS_CONT))
            continue;
        auto frame = Json::parse(buffer, nullptr, false);
        buffer.clear();
        if (!frame.is_object() || frame.value("type", "") != "goal" ||
            frame.value("session_id", "") != session || frame.value("agent_id", "") != "main")
            continue;
        if (!frame.contains("goal") || frame["goal"].is_null())
            return Json(nullptr);
        const auto& g = frame.at("goal");
        return Json{{"objective", g.at("objective")},
                    {"status", g.at("status")},
                    {"turnsUsed", g.value("turns_used", 0LL)},
                    {"tokensUsed", g.value("tokens_used", 0LL)},
                    {"timeUsedSeconds", g.value("wall_clock_ms", 0LL) / 1000}};
    }
#endif
    return std::unexpected("Kimi goal snapshot unavailable. Check KAP and libcurl WebSocket support.");
}

AppSession::Result KimiServer::answer(const Json &interaction) {
    auto id = interaction.value("interaction_id", "");
    if (!identifier(id) || interaction.value("session_id", "") != session)
        return std::unexpected("Invalid Kimi interaction");
    const auto &kind = interaction.at("kind");
    Json reply = {{"kind", kind}};
    if (kind == "approval") {
        const auto &r = interaction.at("request");
        auto question = "Kimi Code • " + r.value("tool_name", "") + "\n" + r.value("action", "");
        if (r.contains("tool_input_display"))
            question += "\n" + r.at("tool_input_display").dump(2).substr(0, 2000);
        bool ok = cb.approve && cb.approve(question) && !(cb.interrupted && cb.interrupted());
        reply["decision"] = ok ? "approved" : "rejected";
    } else if (kind == "question")
        reply["dismissed"] = true;
    else
        return std::unexpected("Unsupported Kimi interaction");
    return request(base + "/interactions/" + id, reply);
}

AppSession::Result KimiServer::compact(std::mutex &mutex, bool &cancel) {
    auto accepted = request(base + ":compact", Json::object());
    if (!accepted)
        return accepted;
    const auto kind = accepted->value("accepted_as", "");
    if (kind != "compact" && kind != "queue")
        return std::unexpected("Kimi did not accept context compaction");
    running = true;
    struct Reset {
        bool &value;
        ~Reset() { value = false; }
    } reset{running};
    bool stopping = false;
    auto deadline = std::chrono::steady_clock::time_point::max();
    for (;;) {
        bool stop;
        {
            std::lock_guard lock(mutex);
            stop = cancel;
        }
        if (stop && !stopping) {
            stopping = true;
            running = false;
            auto ack = request(base + ":cancel", {{"include_background", false}});
            if (!ack)
                return ack;
            deadline = std::chrono::steady_clock::now() + 5s;
        }
        if (std::chrono::steady_clock::now() > deadline)
            return std::unexpected("Kimi cancellation timed out");
        auto state = request(base + ":wait", {{"timeout_ms", 200}});
        if (!state)
            return state;
        auto &pending = state->at("pending_interactions");
        if (!pending.empty() && !stopping) {
            auto answered = answer(pending.front());
            if (!answered)
                return answered;
            continue;
        }
        const auto &info = state->at("session");
        if (info.value("activity", "") == "turn")
            continue;
        if (stopping || info.value("last_turn_outcome", "") == "interrupted")
            return Json{{"status", "interrupted"}};
        if (info.value("last_turn_outcome", "") != "completed")
            return std::unexpected("Kimi context compaction failed");
        if (cb.event) cb.event("kimi/compacted", Json::object());
        report_limits();
        return Json{{"status", "completed"}};
    }
}

AppSession::Result KimiServer::turn(const Json &input, std::mutex &mutex, bool &cancel,
                                    std::deque<std::string> &steers) {
    Json reported;
    auto last = request(base + "/agents/main/turns?page_size=1");
    if (!last)
        return last;
    long long cursor = latest_ordinal(last->at("turns"));
    {
        std::lock_guard lock(mutex);
        if (cancel)
            return Json{{"status", "interrupted"}};
    }
    const bool adopt = input.is_null();
    if (adopt)
        cursor = goal_cursor;
    else {
        auto sent = request(base + "/prompts", {{"prompt_id", prompt_id()}, {"content", input}});
        if (!sent)
            return sent;
        if (sent->value("status", "") != "running" && sent->value("status", "") != "queued")
            return std::unexpected("Kimi did not accept the prompt");
    }
    const auto wait_until = std::chrono::steady_clock::now() + 5s;
    running = true;
    struct Reset {
        bool &value;
        ~Reset() { value = false; }
    } reset{running};
    report_limits();
    auto next_limits = std::chrono::steady_clock::now() + 60s;
    std::map<std::string, std::string> seen;
    bool observed_turn = false;
    bool goal_changed = false, goal_complete = false;
    std::string goal_created;
    bool stopping = false;
    auto deadline = std::chrono::steady_clock::time_point::max();
    for (;;) {
        if (std::chrono::steady_clock::now() >= next_limits) {
            report_limits();
            next_limits = std::chrono::steady_clock::now() + 60s;
        }
        std::string guidance;
        bool stop;
        {
            std::lock_guard lock(mutex);
            stop = cancel;
            if (!stop && !steers.empty()) {
                guidance = std::move(steers.front());
                steers.pop_front();
            }
        }
        if (stop && !stopping) {
            stopping = true;
            running = false;
            auto ack = request(base + ":cancel", {{"include_background", false}});
            if (!ack)
                return ack;
            deadline = std::chrono::steady_clock::now() + 5s;
        }
        if (std::chrono::steady_clock::now() > deadline)
            return std::unexpected("Kimi cancellation timed out");
        auto state = request(base + ":wait", {{"timeout_ms", 200}});
        if (!state)
            return state;
        auto &pending = state->at("pending_interactions");
        if (!pending.empty() && !stopping) {
            if (!guidance.empty()) {
                std::lock_guard lock(mutex);
                steers.push_front(std::move(guidance));
            }
            auto answered = answer(pending.front());
            if (!answered)
                return answered;
            continue;
        }
        if (!guidance.empty()) {
            auto steer = request(base + "/steer",
                                 {{"prompt_id", prompt_id()},
                                  {"content", Json::array({{{"type", "text"}, {"text", guidance}}})}});
            if (!steer && cb.event)
                cb.event("control/error", {{"error", {{"message", steer.error()}}}});
            continue;
        }
        auto progress = turns(cursor);
        if (!progress)
            return progress;
        observed_turn = observed_turn || !progress->empty();
        bool continuation = false;
        for (const auto &t : *progress) {
            // Step usage is the latest model response. The turn aggregate
            // includes repeated inputs, so use it only for older KAP servers.
            const Json* usage = nullptr;
            if (t.contains("steps") && t.at("steps").is_array()) {
                for (const auto& step : t.at("steps"))
                    if (step.contains("usage") && step.at("usage").is_object())
                        usage = &step.at("usage");
            }
            if (!usage && t.contains("usage") && t.at("usage").is_object())
                usage = &t.at("usage");
            if (usage && *usage != reported && cb.event) {
                reported = *usage;
                cb.event("kimi/usage", reported);
            }
            continuation = t.value("continuation", "") == "turn" || t.value("status", "") == "running";
            for (const auto &item : t.at("items")) {
                // KAP drops the goal snapshot on completion. Require the
                // successful main-agent tool decision as positive evidence.
                if (item.value("type", "") == "tool_call" && item.value("status", "") == "ended" &&
                    item.value("outcome", "") == "completed" && item.contains("input") &&
                    item.at("input").is_object()) {
                    auto name = item.value("name", "");
                    auto& args = item.at("input");
                    if (name == "UpdateGoal" || name == "CreateGoal" || name == "SetGoalBudget") {
                        goal_changed = true;
                        if (name == "CreateGoal")
                            goal_created = args.value("objective", "");
                        if (name != "SetGoalBudget")
                            goal_complete = name == "UpdateGoal" && args.value("status", "") == "complete";
                    }
                }
                if (!cb.event)
                    continue;
                const auto type = item.value("type", "");
                auto id = item.value("item_id", "");
                if (type == "assistant_message") {
                    auto text = item.value("text", "");
                    auto &old = seen[id];
                    if (text.starts_with(old) && text.size() > old.size()) {
                        cb.event("item/agentMessage/delta", {{"delta", text.substr(old.size())}});
                        old = std::move(text);
                    }
                } else if (type == "tool_call") {
                    Json tool = {{"type", "tool"},
                                 {"id", id},
                                 {"name", item.value("name", "tool")},
                                 {"args", item.value("input", Json::object())}};
                    if (seen[id].empty()) {
                        cb.event("item/started", {{"item", tool}});
                        seen[id] = "active";
                    }
                    if (item.value("status", "") == "ended" && seen[id] != "done") {
                        // §KAP-TOOL-RESULT (2026-12-17): KAP returns output/error
                        // strings; every CLI reaches PanelSink with an object result.
                        const auto outcome = item.value("outcome", "completed");
                        tool["result"] = {{"status", outcome == "failed" ? "error"
                                                       : outcome == "interrupted" ? "cancelled" : "success"}};
                        if (item.contains("output")) tool["result"]["output"] = item.at("output");
                        if (item.contains("error")) tool["result"]["error"] = item.at("error");
                        cb.event("item/completed", {{"item", tool}});
                        seen[id] = "done";
                    }
                }
            }
            if (t.value("status", "") == "ended")
                cursor = t.at("ordinal").get<long long>();
        }
        const auto &info = state->at("session");
        if (info.value("activity", "") == "turn" || continuation)
            continue;
        {
            std::lock_guard lock(mutex);
            if (!stopping && (!steers.empty() || cancel))
                continue;
        }
        auto outcome = info.value("last_turn_outcome", "");
        if (stopping || outcome == "interrupted")
            return Json{{"status", "interrupted"}};
        if (outcome != "completed")
            return std::unexpected("Kimi turn failed. Check kimi login and the selected model.");
        // §KAP-COMPACT-TURN (2026-12-17): /prompts can return before KAP has
        // published the new turn. The idle session and completed outcome still
        // describe the preceding compaction until that new ordinal appears.
        if (!observed_turn && adopt && std::chrono::steady_clock::now() > wait_until)
            return Json{{"status", "completed"}, {"waiting", true}};
        if (!observed_turn)
            continue;
        goal_cursor = cursor;
        if (goal_changed) {
            report_limits();
            return Json{{"status", "completed"},
                        {"goalChanged", true},
                        {"goalComplete", goal_complete},
                        {"goalCreated", goal_created}};
        }
        report_limits();
        return Json{{"status", "completed"}};
    }
}
} // namespace workbench
