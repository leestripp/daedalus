// SPDX-License-Identifier: BSL-1.0
#include "OpenCodeServer.h"
#include <curl/curl.h>
#include <fcntl.h>
#include <map>
#include <spawn.h>
#include <sys/random.h>
#include <sys/wait.h>
#include <thread>

namespace workbench {
using namespace std::chrono_literals;
namespace {
using Json = AppSession::Json;
bool valid(const std::string &id) {
    return !id.empty() && id.size() < 200 &&
           id.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") ==
               id.npos;
}
size_t receive(char *data, size_t size, size_t count, void *context) {
    auto &result = *static_cast<std::string *>(context);
    if (result.size() + size * count > 32 * 1024 * 1024)
        return 0;
    try {
        result.append(data, size * count);
    } catch (...) {
        return 0;
    }
    return size * count;
}
} // namespace
OpenCodeServer::~OpenCodeServer() {
    if (output >= 0)
        close(output);
    if (pid <= 0)
        return;
    kill(-pid, SIGTERM);
    for (int i = 0; i < 50; ++i) {
        if (waitpid(pid, nullptr, WNOHANG) == pid)
            return;
        std::this_thread::sleep_for(20ms);
    }
    kill(-pid, SIGKILL);
    while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {
    }
}

AppSession::Result OpenCodeServer::start(const std::string &cwd, const std::string &relay) {
    // §OpenCode 2026-12-23: discovery and history restoration start
    // concurrently. OpenCode migrates its shared SQLite store at startup.
    static std::mutex startup;
    std::lock_guard lock(startup);
    unsigned char random[24];
    if (getrandom(random, sizeof random, 0) != sizeof random)
        return std::unexpected("Cannot prepare OpenCode credentials");
    std::string password;
    for (auto byte : random) {
        constexpr auto hex = "0123456789abcdef";
        password += hex[byte >> 4];
        password += hex[byte & 15];
    }
    auth = "opencode:" + password;
    Json config = {{"permission", "ask"}, {"autoupdate", false}};
    if (!relay.empty())
        config["mcp"]["monkeybyte"] = {{"type", "local"},
                                       {"command", {relay, "--desktop-mcp", desktop.path}}};
    std::string pass = "OPENCODE_SERVER_PASSWORD=" + password;
    std::string settings = "OPENCODE_CONFIG_CONTENT=" + config.dump();
    std::vector<char *> env{pass.data(), settings.data()};
    for (auto p = environ; *p; ++p) {
        std::string_view key(*p);
        if (!key.starts_with("OPENCODE_SERVER_") && !key.starts_with("OPENCODE_CONFIG_CONTENT="))
            env.push_back(*p);
    }
    env.push_back(nullptr);
    int pipes[2];
    if (pipe2(pipes, O_CLOEXEC))
        return std::unexpected("Cannot create OpenCode startup pipe");
    output = pipes[0];
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_addchdir_np(&actions, cwd.c_str());
    posix_spawn_file_actions_addopen(&actions, 0, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_adddup2(&actions, pipes[1], 1);
    posix_spawn_file_actions_addclosefrom_np(&actions, 3);
    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP);
    posix_spawnattr_setpgroup(&attr, 0);
    std::string args[]{"opencode", "serve", "--hostname", "127.0.0.1", "--port", "0"};
    std::vector<char *> argv;
    for (auto &arg : args)
        argv.push_back(arg.data());
    argv.push_back(nullptr);
    auto rc = posix_spawnp(&pid, "opencode", &actions, &attr, argv.data(), env.data());
    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&actions);
    close(pipes[1]);
    if (rc) {
        pid = -1;
        return std::unexpected("Cannot start opencode serve");
    }
    constexpr std::string_view prefix = "opencode server listening on http://127.0.0.1:";
    std::string line;
    auto deadline = std::chrono::steady_clock::now() + 30s;
    while (std::chrono::steady_clock::now() < deadline && line.size() < 8192) {
        desktop.pump(cb, false);
        if (cb.interrupted && cb.interrupted())
            break;
        pollfd fd{output, POLLIN, 0};
        if (poll(&fd, 1, 50) <= 0)
            continue;
        char ch;
        if (read(output, &ch, 1) != 1)
            break;
        if (ch != '\n') {
            line += ch;
            continue;
        }
        if (line.starts_with(prefix)) {
            auto port = line.substr(prefix.size());
            if (port.empty() || port.size() > 5 || port.find_first_not_of("0123456789") != port.npos)
                break;
            origin = "http://127.0.0.1:" + port + "/api";
            return Json::object();
        }
        line.clear();
    }
    return std::unexpected("OpenCode server did not start. Check opencode serve.");
}

AppSession::Result OpenCodeServer::request(const std::string &path, const Json &body) {
    std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(), curl_easy_cleanup);
    if (!curl)
        return std::unexpected("Cannot initialize OpenCode HTTP");
    auto h = curl.get();
    std::string out, url = origin + path, payload = body.dump();
    curl_easy_setopt(h, CURLOPT_URL, url.c_str());
    curl_easy_setopt(h, CURLOPT_USERPWD, auth.c_str());
    curl_easy_setopt(h, CURLOPT_NOPROXY, "*");
    curl_easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(h, CURLOPT_TIMEOUT, 30L);
    curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, receive);
    curl_easy_setopt(h, CURLOPT_WRITEDATA, &out);
    auto headers = curl_slist_append(nullptr, "Content-Type: application/json");
    curl_easy_setopt(h, CURLOPT_HTTPHEADER, headers);
    if (!body.is_null())
        curl_easy_setopt(h, CURLOPT_POSTFIELDS, payload.c_str());
    // A CLI may need the MCP handshake to finish before replying to HTTP.
    curl_easy_setopt(h, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(h, CURLOPT_XFERINFODATA, this);
    curl_easy_setopt(
        h, CURLOPT_XFERINFOFUNCTION,
        +[](void *data, curl_off_t, curl_off_t, curl_off_t, curl_off_t) noexcept -> int {
            auto &server = *static_cast<OpenCodeServer *>(data);
            try {
                server.desktop.pump(server.cb,
                                    server.active && !(server.cb.interrupted && server.cb.interrupted()));
            } catch (...) {
                return 1;
            }
            return 0;
        });
    auto rc = curl_easy_perform(h);
    curl_slist_free_all(headers);
    long status = 0;
    curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &status);
    if (rc != CURLE_OK)
        return std::unexpected(std::string("OpenCode: ") + curl_easy_strerror(rc));
    if (status == 204)
        return Json::object();
    auto result = Json::parse(out, nullptr, false);
    if (!result.is_object())
        return std::unexpected("OpenCode native session API unavailable. Update OpenCode.");
    if (status < 200 || status >= 300)
        return std::unexpected("OpenCode: " + result.value("message", std::to_string(status)));
    return result;
}

AppSession::Result OpenCodeServer::catalog() {
    auto models = request("/model");
    if (!models)
        return models;
    Json rows = Json::array();
    for (const auto &model : models->at("data")) {
        // §OpenCode 2026-12-23: 1.19.6 advertises native models but its
        // session runner fails before starting a step for these models.
        if (model.at("api").value("type", "") != "aisdk")
            continue;
        auto name = model.value("providerID", "") + "/" + model.value("id", "");
        rows.push_back({{"id", name}, {"label", name}, {"levels", Json::array()}, {"default", false}});
        if (name == "opencode/muse-ember-1.1-free")
            std::swap(rows.front(), rows.back());
    }
    if (rows.empty())
        return std::unexpected("No compatible OpenCode models. Check OpenCode provider settings.");
    return rows;
}

AppSession::Result OpenCodeServer::open(const Json &params) {
    auto id = params.value("threadId", "");
    auto name = params.value("model", "");
    Json options = Json::object();
    if (!name.empty()) {
        auto slash = name.find('/');
        if (slash == name.npos)
            return std::unexpected("Choose an OpenCode provider/model");
        options["model"] = {{"providerID", name.substr(0, slash)}, {"id", name.substr(slash + 1)}};
    }
    bool resume = !id.empty();
    if (resume && !valid(id))
        return std::unexpected("Invalid OpenCode session");
    auto session = resume ? request("/session/" + id) : request("/session", options);
    if (!session)
        return session;
    auto &data = session->at("data");
    std::error_code ec;
    if (!std::filesystem::equivalent(data.at("location").value("directory", ""), params.value("cwd", ""), ec))
        return std::unexpected("OpenCode session belongs to another workspace");
    if (!valid(data.value("id", "")) || (resume && data.at("id") != id))
        return std::unexpected("OpenCode session mismatch");
    id = data.at("id");
    base = "/session/" + id;
    auto current = data.value("model", Json::object());
    if (resume && !name.empty() && current.value("providerID", "") + "/" + current.value("id", "") != name) {
        auto change = request(base + "/model", options);
        if (!change)
            return change;
    }
    if (resume) {
        auto events = history(params.value("historyOnly", false));
        if (!events)
            return events;
    }
    return Json{{"thread", {{"id", id}}}};
}

AppSession::Result OpenCodeServer::history(bool replay) {
    Json batch = Json::array();
    while (true) {
        auto events = request(base + "/history?limit=100&after=" + std::to_string(seq));
        if (!events)
            return events;
        const auto &rows = events->at("data");
        for (const auto &event : rows) {
            auto next = event.at("durable").at("seq").get<long long>();
            if (next <= seq)
                return std::unexpected("Invalid OpenCode event cursor");
            seq = next;
            auto type = event.value("type", "");
            const auto &data = event.at("data");
            if (replay && cb.event) {
                if (type == "session.next.prompted")
                    cb.event("history/message", {{"role", "user"}, {"text", data.at("prompt").at("text")}});
                if (type == "session.next.step.ended" && data.contains("tokens"))
                    cb.event("opencode/usage", data.at("tokens"));
                if (type == "session.next.text.ended")
                    cb.event("history/message", {{"role", "assistant"}, {"text", data.at("text")}});
            }
            if (active)
                batch.push_back(event);
        }
        if (rows.size() < 100)
            return batch;
        if (cb.interrupted && cb.interrupted() && !active)
            return std::unexpected("OpenCode history cancelled");
    }
}

AppSession::Result OpenCodeServer::turn(const std::string &text, std::mutex &mutex, bool &cancel,
                                        std::deque<std::string> &steers, bool &accepting) {
    active = true;
    struct Reset {
        bool &flag;
        ~Reset() { flag = false; }
    } reset{active};
    auto send = [&](const std::string &message, const char *mode) {
        return request(base + "/prompt", {{"prompt", {{"text", message}}}, {"delivery", mode}});
    };
    if (cb.interrupted && cb.interrupted())
        return Json{{"status", "interrupted"}};
    auto sent = send(text, "queue");
    if (!sent)
        return sent;
    std::map<std::string, Json> tools;
    std::string pending = sent->at("data").at("id");
    auto last = std::chrono::steady_clock::now();
    for (;;) {
        bool stop = false;
        std::deque<std::string> guidance;
        {
            std::lock_guard lock(mutex);
            stop = cancel;
            guidance.swap(steers);
        }
        if (stop || (cb.interrupted && cb.interrupted())) {
            auto interrupted = request(base + "/interrupt", Json::object());
            if (!interrupted)
                return interrupted;
            return Json{{"status", "interrupted"}};
        }
        desktop.pump(cb, true);
        for (const auto &message : guidance) {
            auto steer = send(message, "steer");
            if (!steer) {
                if (cb.event)
                    cb.event("control/error", {{"error", {{"message", steer.error()}}}});
            } else
                pending = steer->at("data").at("id");
        }
        auto batch = history(false);
        if (!batch)
            return batch;
        bool finished = false;
        for (const auto &event : *batch) {
            last = std::chrono::steady_clock::now();
            auto type = event.value("type", "");
            const auto &data = event.at("data");
            if (type == "session.next.prompted" && data.value("messageID", "") == pending)
                pending.clear();
            if (type == "session.next.step.failed")
                return std::unexpected(data.at("error").value("message", "OpenCode step failed"));
            if (type == "session.next.step.started")
                finished = false;
            if (type == "session.next.step.ended")
                finished = pending.empty() && data.value("finish", "") != "tool-calls";
            if (!cb.event)
                continue;
            if (type == "session.next.step.ended" && data.contains("tokens"))
                cb.event("opencode/usage", data.at("tokens"));
            if (type == "session.next.text.ended")
                cb.event("item/agentMessage/delta", {{"delta", data.at("text")}});
            auto id = data.value("callID", "");
            if (type == "session.next.tool.called") {
                tools[id] = {
                    {"type", "tool"}, {"id", id}, {"name", data.at("tool")}, {"args", data.at("input")}};
                cb.event("item/started", {{"item", tools[id]}});
            }
            if ((type == "session.next.tool.success" || type == "session.next.tool.failed") &&
                tools.contains(id)) {
                tools[id]["result"] = {
                    {"status", type.ends_with("success") ? "success" : "error"},
                    {"output", data.contains("content") ? data.at("content").dump() : data.dump()}};
                cb.event("item/completed", {{"item", tools[id]}});
                tools.erase(id);
            }
        }
        if (finished) {
            std::lock_guard lock(mutex);
            if (cancel || !steers.empty())
                continue;
            accepting = false;
            return Json{{"status", "completed"}};
        }
        for (const std::string kind : {"permission", "question"}) {
            auto requests = request(base + "/" + kind);
            if (!requests)
                return requests;
            for (const auto &item : requests->at("data")) {
                auto id = item.value("id", "");
                if (!valid(id))
                    return std::unexpected("Invalid OpenCode request ID");
                auto path = base + "/" + kind + "/" + id;
                if (kind == "question") {
                    auto rejected = request(path + "/reject", Json::object());
                    if (!rejected)
                        return rejected;
                    if (cb.event)
                        cb.event("control/error",
                                 {{"error", {{"message", "OpenCode questions require a chat follow-up."}}}});
                } else {
                    bool allow = cb.approve && cb.approve(item.value("action", "OpenCode") + "\n" +
                                                          item.at("resources").dump());
                    auto reply = request(path + "/reply", {{"reply", allow ? "once" : "reject"}});
                    if (!reply)
                        return reply;
                }
                last = std::chrono::steady_clock::now();
            }
        }
        if (std::chrono::steady_clock::now() - last > 5min) {
            request(base + "/interrupt", Json::object());
            return std::unexpected("OpenCode stopped reporting progress. Check the selected model.");
        }
        std::this_thread::sleep_for(125ms);
    }
}
} // namespace workbench
