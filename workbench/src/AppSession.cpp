// SPDX-License-Identifier: BSL-1.0
#include "DesktopMcp.h"
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <filesystem>
#include <poll.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <workbench/AppSession.h>
#include <workbench/CliAgents.h>

namespace workbench {
using namespace std::chrono_literals;
namespace {
using Json = AppSession::Json;
std::string field(const Json &j, const char *key) {
    auto it = j.find(key);
    return it != j.end() && it->is_string() ? it->get<std::string>() : "";
}
Json input(std::string text) { return Json::array({{{"type", "text"}, {"text", std::move(text)}}}); }
} // namespace

struct AppSession::Impl {
    Callbacks cb;
    DesktopMcp desktop;
    bool acp = false, can_close = false;
    std::string relay;

    explicit Impl(Callbacks c) : cb(std::move(c)) {}
    pid_t child = -1;
    int fd = -1;
    int sequence = 0;
    std::jthread reader;
    std::mutex mutex;
    std::condition_variable ready;
    std::deque<std::pair<Json, size_t>> frames;
    std::deque<std::string> steers;
    std::string thread, failure;
    bool active = false, cancel = false, native = false;
    size_t buffered = 0;
    static constexpr size_t limit = 32 * 1024 * 1024;

    ~Impl() {
        if (fd >= 0) {
            shutdown(fd, SHUT_RDWR);
            if (reader.joinable())
                reader.join();
            close(fd);
        }
        if (child <= 0)
            return;
        for (int i = 0; i < 50; ++i) {
            auto r = waitpid(child, nullptr, WNOHANG);
            if (r == child || (r < 0 && errno == ECHILD))
                return;
            if (i == 30)
                kill(child, SIGTERM);
            std::this_thread::sleep_for(20ms);
        }
        kill(child, SIGKILL);
        while (waitpid(child, nullptr, 0) < 0 && errno == EINTR) {
        }
    }

    std::string read_loop() {
        std::string line;
        char bytes[16384];
        for (;;) {
            auto n = recv(fd, bytes, sizeof bytes, 0);
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0)
                return "Agent disconnected. Check the installed app-server version before retrying.";
            line.append(bytes, n);
            if (line.size() > limit)
                return "Agent frame too large";
            size_t start = 0, end;
            while ((end = line.find('\n', start)) != std::string::npos) {
                auto size = end - start;
                auto msg = Json::parse(line.begin() + start, line.begin() + end, nullptr, false);
                start = end + 1;
                if (!msg.is_object())
                    return "Invalid app-server JSON";
                if (native && field(msg, "method") == "icarus/pending" && cb.pending) {
                    cb.pending();
                    continue;
                }
                std::lock_guard lock(mutex);
                buffered += size;
                if (buffered > limit || frames.size() > 32768)
                    return "Agent event backlog exceeded";
                frames.emplace_back(std::move(msg), size);
                ready.notify_one();
            }
            line.erase(0, start);
        }
    }
    bool send_frame(Json msg) {
        if (acp)
            msg["jsonrpc"] = "2.0";
        auto line = msg.dump(-1, ' ', false, Json::error_handler_t::replace) + "\n";
        for (size_t off = 0; off < line.size();) {
            auto n = send(fd, line.data() + off, line.size() - off, MSG_NOSIGNAL | MSG_DONTWAIT);
            if (n < 0 && errno == EINTR)
                continue;
            if (n < 0 && errno == EAGAIN) {
                pollfd p{fd, POLLOUT, 0};
                if (poll(&p, 1, 1000) > 0)
                    continue;
            }
            if (n <= 0)
                return false;
            off += n;
        }
        return true;
    }
    Result exchange(std::string method, Json params, bool running = false) {
        {
            std::lock_guard lock(mutex);
            if (cancel)
                return std::unexpected("Cancelled before sending request");
        }
        int id = ++sequence;
        if (!send_frame({{"id", id}, {"method", method}, {"params", params}}))
            return std::unexpected("Cannot write to agent");
        std::string turn = acp && running ? std::to_string(id) : "";
        bool interrupted = false;
        auto deadline = std::chrono::steady_clock::now() + 40s;
        for (;;) {
            if (cb.interrupted && cb.interrupted()) {
                std::lock_guard lock(mutex);
                cancel = true;
            }
            desktop.pump(cb,
                         running && !interrupted && !turn.empty() && !(cb.interrupted && cb.interrupted()));
            std::unique_lock lock(mutex);
            if (cancel && !interrupted) {
                if (turn.empty())
                    return std::unexpected("Cancelled during startup");
                interrupted = true;
                deadline = std::chrono::steady_clock::now() + 4s;
                lock.unlock();
                if (acp)
                    send_frame({{"method", "session/cancel"}, {"params", {{"sessionId", thread}}}});
                else
                    send_frame({{"id", ++sequence},
                                {"method", "turn/interrupt"},
                                {"params", {{"threadId", thread}, {"turnId", turn}}}});
                continue;
            }
            if ((turn.empty() || interrupted) && std::chrono::steady_clock::now() > deadline)
                return std::unexpected("Agent response timed out");
            if (!steers.empty() && !turn.empty() && !interrupted) {
                auto text = std::move(steers.front());
                steers.pop_front();
                lock.unlock();
                if (!send_frame(
                        {{"id", ++sequence},
                         {"method", "turn/steer"},
                         {"params",
                          {{"threadId", thread}, {"expectedTurnId", turn}, {"input", input(text)}}}}))
                    return std::unexpected("Could not steer agent");
                continue;
            }
            if (frames.empty()) {
                if (!failure.empty())
                    return std::unexpected(failure);
                ready.wait_for(lock, 100ms);
                continue;
            }
            Json f = std::move(frames.front().first);
            buffered -= frames.front().second;
            frames.pop_front();
            lock.unlock();
            auto name = field(f, "method");
            if (name.empty()) {
                if (f.contains("error") && !f["error"].is_null()) {
                    auto message = field(f["error"], "message");
                    if (f["id"] == id)
                        return std::unexpected(message.empty() ? "Request rejected" : message);
                    if (cb.event)
                        cb.event("control/error", f);
                    continue;
                }
                if (f["id"] != id)
                    continue;
                if (!f["result"].is_object())
                    return std::unexpected("Malformed agent reply");
                if (!running)
                    return f["result"];
                if (acp) {
                    auto reason = field(f["result"], "stopReason");
                    if (reason.empty())
                        return std::unexpected("Missing ACP stop reason");
                    if (reason != "end_turn" && reason != "cancelled")
                        return std::unexpected("Kimi stopped: " + reason);
                    return Json{{"status", reason == "cancelled" ? "interrupted" : "completed"}};
                }
                turn = field(f["result"]["turn"], "id");
                if (turn.empty())
                    return std::unexpected("Missing turn ID");
                continue;
            }
            auto &p = f["params"];
            if (!p.is_object())
                continue;
            if (acp) {
                bool matches = !thread.empty() && field(p, "sessionId") == thread;
                if (f.contains("id")) {
                    Json reply = {{"id", f["id"]}};
                    if (name == "session/request_permission") {
                        Json outcome = {{"outcome", "cancelled"}};
                        for (auto &option : p["options"]) {
                            auto choice = field(option, "optionId");
                            if (field(option, "kind") != "allow_once" || choice.empty())
                                continue;
                            if (matches && running && !interrupted && p["toolCall"].is_object() &&
                                cb.approve && cb.approve("Kimi Code request\n" + p["toolCall"].dump(2)))
                                outcome = {{"outcome", "selected"}, {"optionId", choice}};
                            break;
                        }
                        reply["result"] = {{"outcome", outcome}};
                    } else
                        reply["error"] = {{"code", -32601}, {"message", "Unsupported request"}};
                    if (!send_frame(reply))
                        return std::unexpected("ACP reply failed");
                } else if (matches && name == "session/update" && cb.event) {
                    auto &u = p["update"];
                    auto kind = field(u, "sessionUpdate");
                    if (!running) {
                        if ((kind == "agent_message_chunk" || kind == "user_message_chunk") &&
                            field(u["content"], "type") == "text")
                            cb.event("history/message", {{"role", kind == "user_message_chunk" ? "user" : "assistant"},
                                                         {"text", field(u["content"], "text")}});
                        continue;
                    }
                    if (kind == "agent_message_chunk" && field(u["content"], "type") == "text")
                        cb.event("item/agentMessage/delta", {{"delta", field(u["content"], "text")}});
                    if (kind == "tool_call" || kind == "tool_call_update") {
                        auto status = field(u, "status");
                        if (kind == "tool_call" || status == "completed" || status == "failed")
                            cb.event(kind == "tool_call" ? "item/started" : "item/completed",
                                     {{"item",
                                       {{"type", "tool"},
                                        {"id", field(u, "toolCallId")},
                                        {"name", field(u, "title")},
                                        {"args", u["rawInput"]},
                                        {"result", u["content"]}}}});
                    }
                }
                continue;
            }
            auto tid = field(p, "threadId");
            auto current = field(p, "turnId");
            if (current.empty() && p.contains("turn"))
                current = field(p["turn"], "id");
            bool matches = running && tid == thread && (current.empty() || current == turn);
            if (f.contains("id")) {
                // §Router (2026-12-14): reverse requests require an acknowledged turn.
                matches = matches && !turn.empty() && current == turn;
                Json reply = {{"id", f["id"]}};
                if (!native && name == "mcpServer/elicitation/request") {
                    // §CLI 2026-12-15. Only handle simple yes/no forms from this
                    // session's own MCP service. Never synthesize form fields.
                    const auto schema = p.value("requestedSchema",Json::object());
                    bool confirmation = field(p,"mode")=="form" && schema.is_object() &&
                        schema.value("properties",Json::object()).empty() &&
                        schema.value("required",Json::array()).empty();
                    bool ok = matches && !interrupted && !relay.empty() && confirmation &&
                              field(p,"serverName")=="monkeybyte" && cb.approve &&
                              cb.approve("Codex • MonkeyByte MCP\n"+field(p,"message"));
                    reply["result"] = {{"action",ok ? "accept" : "decline"},
                                       {"content",ok ? Json::object() : Json(nullptr)}};
                } else if (name == "item/commandExecution/requestApproval" ||
                           name == "item/fileChange/requestApproval") {
                    auto detail = field(p, "command");
                    if (name == "item/fileChange/requestApproval" || detail.empty() ||
                        p.contains("networkApprovalContext") || p.contains("additionalPermissions"))
                        detail = p.dump(2);
                    else
                        detail = field(p, "cwd") + "\n" + field(p, "reason") + "\n" + detail;
                    bool ok = matches && !interrupted && cb.approve && cb.approve(name + "\n" + detail);
                    reply["result"] = {{"decision", ok ? "accept" : "decline"}};
                } else
                    reply["error"] = {{"code", -32601}, {"message", "Unsupported client request"}};
                if (!send_frame(reply))
                    return std::unexpected("Approval reply failed");
                continue;
            }
            if (!native && name.starts_with("icarus/"))
                continue;
            if (name == "icarus/catalog" || name == "icarus/background" || name == "icarus/approved") {
                if (cb.event)
                    cb.event(name, p);
                continue;
            }
            if (!matches)
                continue;
            if (!turn.empty() && name == "turn/completed") {
                if (current.empty())
                    return std::unexpected("Missing completed turn ID");
                if (field(p["turn"], "status").empty())
                    return std::unexpected("Missing final status");
                return p["turn"];
            }
            if (cb.event)
                cb.event(name, p);
        }
    }
    Result read(const std::string &id, const std::string &cwd, bool history) {
        auto data = exchange("thread/read", {{"threadId", id}, {"includeTurns", history}});
        if (!data)
            return data;
        const auto &thread_info = (*data)["thread"];
        std::error_code ec;
        if (field(thread_info, "id") != id ||
            !std::filesystem::equivalent(field(thread_info, "cwd"), cwd, ec))
            return std::unexpected("Saved Codex conversation belongs to another workspace");
        return thread_info;
    }
    Result launch(const CliAgent &driver) {
        if (fd >= 0)
            return std::unexpected("Session already open");
        native = driver.protocol == Protocol::Icarus;
        acp = driver.protocol == Protocol::Acp;
        int pair[2];
        if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair))
            return std::unexpected(std::strerror(errno));
        fd = pair[0];
        // Preserve the parent's terminal. Only the child has JSON on 0/1.
        posix_spawn_file_actions_t actions;
        posix_spawn_file_actions_init(&actions);
        posix_spawn_file_actions_adddup2(&actions, pair[1], 0);
        posix_spawn_file_actions_adddup2(&actions, pair[1], 1);
        posix_spawn_file_actions_addclosefrom_np(&actions, 3);
        std::string exe = driver.command, arg = driver.argument;
        // Prefer the matching installed sibling or the canonical superbuild
        // sibling. Never resolve a project-local executable from the chat cwd.
        if (native) {
            namespace fs = std::filesystem;
            std::error_code ec;
            auto dir = fs::read_symlink("/proc/self/exe", ec).parent_path();
            if (!ec) {
                if (fs::is_regular_file(dir / "icarus", ec))
                    exe = (dir / "icarus").string();
                else if (dir.filename() == "monkeybyte" && dir.parent_path().filename() == "build" &&
                         fs::is_regular_file(dir.parent_path() / "icarus" / "icarus", ec))
                    exe = (dir.parent_path() / "icarus" / "icarus").string();
            }
        }
        std::string config, flag = "-c";
        if (!native && !acp && !relay.empty()) {
            config = "mcp_servers.monkeybyte={command=" + Json(relay).dump() + ",args=[\"--desktop-mcp\"," +
                     Json(desktop.path).dump() + "]}";
        }
        char *argv[] = {exe.data(), arg.data(), config.empty() ? nullptr : flag.data(), config.data(),
                        nullptr};
        // A terminal Ctrl+C belongs to the client. Deliver turn/interrupt
        // instead of killing the server along with its foreground group.
        posix_spawnattr_t attrs;
        posix_spawnattr_init(&attrs);
        posix_spawnattr_setflags(&attrs, POSIX_SPAWN_SETPGROUP);
        posix_spawnattr_setpgroup(&attrs, 0);
        auto err = posix_spawnp(&child, exe.c_str(), &actions, &attrs, argv, environ);
        posix_spawnattr_destroy(&attrs);
        posix_spawn_file_actions_destroy(&actions);
        close(pair[1]);
        if (err) {
            child = -1;
            return std::unexpected("Cannot launch " + exe + ": " + std::strerror(err));
        }
        reader = std::jthread([this] {
            std::string why;
            try {
                why = read_loop();
            } catch (const std::exception &) {
                why = "Invalid agent event";
            }
            std::lock_guard lock(mutex);
            failure = std::move(why);
            ready.notify_one();
        });
        if (acp) {
            auto hello =
                exchange("initialize", {{"protocolVersion", 1}, {"clientCapabilities", Json::object()}});
            if (!hello)
                return hello;
            if ((*hello)["protocolVersion"] != 1)
                return std::unexpected("Incompatible ACP version");
            can_close = (*hello)["agentCapabilities"]["sessionCapabilities"].contains("close");
            return hello;
        }
        auto result =
            exchange("initialize", {{"clientInfo", {{"name", "daedalus_host"}, {"version", "1"}}}});
        if (!result)
            return result;
        if (native && (!result->contains("protocolVersion") || result->at("protocolVersion") != 1))
            return std::unexpected("Incompatible Icarus");
        if (!send_frame({{"method", "initialized"}, {"params", Json::object()}}))
            return std::unexpected("Initialization failed");
        return result;
    }
};

AppSession::AppSession(Callbacks c) : impl_(std::make_unique<Impl>(std::move(c))) {}
AppSession::~AppSession() = default;

AppSession::Result AppSession::icarus_request(std::string method, Json params) {
    AppSession session({});
    auto ready = session.impl_->launch(*cli_agent("icarus"));
    if (!ready)
        return ready;
    return session.impl_->exchange(std::move(method), std::move(params));
}

AppSession::Result AppSession::kimi_options(const std::string &workspace) {
    AppSession session({});
    auto result = session.open_cli("kimi", {{"cwd", workspace}});
    if (!result)
        return result;
    auto options = result->value("configOptions", Json::array());
    // Discovery sessions never receive a prompt.
    if (session.impl_->can_close)
        session.impl_->exchange("session/close", {{"sessionId", session.impl_->thread}});
    return options;
}

// Normalize discovery for the desktop. "id" is the CLI selection key,
// "label" is presentation only. Never infer capabilities from a model name.
AppSession::Result AppSession::catalog(std::string_view id, const std::string &workspace) {
    const auto *driver = cli_agent(id);
    if (!driver)
        return std::unexpected("Unknown CLI agent");
    Json rows = Json::array();
    if (driver->protocol == Protocol::Acp) {
        if (workspace.empty())
            return rows;
        auto options = kimi_options(workspace);
        if (!options)
            return options;
        Json levels = Json::array();
        for (const auto &option : *options) {
            for (const auto &entry : option.value("options", Json::array())) {
                auto value = field(entry, "value");
                if (value.empty())
                    continue;
                if (field(option, "id") == "model")
                    rows.push_back({{"id", value},
                                    {"label", value},
                                    {"default", value == field(option, "currentValue")}});
                if (field(option, "id") == "thinking")
                    levels.push_back(value);
            }
        }
        for (auto &row : rows)
            row["levels"] = levels;
        return rows;
    }
    auto list = models(driver->protocol == Protocol::Codex);
    if (!list)
        return list;
    for (const auto &model : *list) {
        auto key = field(model, "model");
        if (key.empty())
            continue;
        auto label = driver->protocol == Protocol::Icarus
                         ? field(model, "provider") + " - " + field(model, "displayName")
                         : key;
        Json levels = Json::array();
        for (const auto &entry : model.value("supportedReasoningEfforts", Json::array())) {
            auto level = field(entry, "reasoningEffort");
            if (!level.empty())
                levels.push_back(level);
        }
        rows.push_back({{"id", key},
                        {"label", label},
                        {"levels", levels},
                        {"default", model.value("isDefault", false)}});
    }
    return rows;
}

AppSession::Result AppSession::models(bool codex) {
    AppSession session({});
    auto r = session.impl_->launch(*cli_agent(codex ? "codex" : "icarus"));
    if (!r)
        return r;
    Json models = Json::array(), params = Json::object();
    for (int i = 0; i < 100; ++i) {
        auto page = session.impl_->exchange("model/list", params);
        if (!page)
            return page;
        if (!(*page)["data"].is_array())
            return std::unexpected("Invalid model list");
        for (auto &m : (*page)["data"])
            models.push_back(m);
        auto cursor = field(*page, "nextCursor");
        if (cursor.empty())
            return models;
        params["cursor"] = cursor;
    }
    return std::unexpected("Too many model pages");
}

AppSession::Result AppSession::read_codex_thread(const std::string &id, const std::string &workspace) {
    AppSession session({});
    auto result = session.impl_->launch(*cli_agent("codex"));
    if (!result)
        return result;
    return session.impl_->read(id, workspace, true);
}

AppSession::Result AppSession::open(bool codex, Json params) {
    return open_cli(codex ? "codex" : "icarus", std::move(params));
}

AppSession::Result AppSession::open_cli(std::string_view id, Json params) {
    auto driver = cli_agent(id);
    if (!driver)
        return std::unexpected("Unknown CLI agent");
    const bool codex = driver->protocol == Protocol::Codex;
    if (params.contains("desktopMcpTools")) {
        if (!impl_->desktop.start(params.at("desktopMcpTools")))
            return std::unexpected("Desktop bridge failed");
        params.erase("desktopMcpTools");
        impl_->relay = std::filesystem::read_symlink("/proc/self/exe").string();
        if (driver->protocol == Protocol::Icarus)
            params["desktopMcpSocket"] = impl_->desktop.path;
    }
    auto r = impl_->launch(*driver);
    if (!r)
        return r;
    auto resume = params.contains("threadId");
    if (impl_->acp) {
        Json servers = Json::array();
        if (!impl_->relay.empty())
            servers.push_back({{"name", "monkeybyte"},
                               {"command", impl_->relay},
                               {"args", Json::array({"--desktop-mcp", impl_->desktop.path})},
                               {"env", Json::array()}});
        Json start = {{"cwd", params.at("cwd")}, {"mcpServers", servers}};
        if (resume)
            start["sessionId"] = impl_->thread = field(params, "threadId");
        auto result = impl_->exchange(resume ? "session/load" : "session/new", start);
        if (!result)
            return std::unexpected(result.error() + " (check kimi acp --login or clear the session)");
        if (!resume)
            impl_->thread = field(*result, "sessionId");
        if (impl_->thread.empty())
            return std::unexpected("Missing Kimi session ID");
        for (auto key : {"model", "thinking"}) {
            auto value = field(params, key);
            if (value.empty())
                continue;
            auto changed =
                impl_->exchange("session/set_config_option",
                                {{"sessionId", impl_->thread}, {"configId", key}, {"value", value}});
            if (!changed)
                return changed;
        }
        (*result)["thread"] = {{"id", impl_->thread}};
        return result;
    }
    if (resume) {
        auto check = impl_->read(field(params, "threadId"), field(params, "cwd"), false);
        if (!check)
            return check;
    }
    auto result = impl_->exchange(resume ? "thread/resume" : "thread/start", params);
    if (!result)
        return result;
    if (codex) {
        const auto actual = field((*result)["sandbox"], "type");
        // Check the actual mode before exposing desktop writes, including on resume.
        const auto requested = field(params, "sandbox");
        if (!((requested == "danger-full-access" && actual == "dangerFullAccess") ||
              (requested == "workspace-write" && actual == "workspaceWrite") ||
              (requested == "read-only" && actual == "readOnly")))
            return std::unexpected("Codex did not confirm the selected sandbox");
    }
    auto thread = field((*result)["thread"], "id");
    if (thread.empty())
        return std::unexpected("Missing thread ID");
    if (resume && thread != field(params, "threadId"))
        return std::unexpected("Resumed thread ID mismatch");
    std::error_code ec;
    if (!std::filesystem::equivalent(field(*result, "cwd"), field(params, "cwd"), ec))
        return std::unexpected("Agent workspace mismatch");
    impl_->thread = std::move(thread);
    return result;
}

AppSession::Result AppSession::turn(std::string text, bool compress, const std::string &effort) {
    {
        std::lock_guard lock(impl_->mutex);
        if (impl_->thread.empty())
            return std::unexpected("No open thread");
        if (impl_->active)
            return std::unexpected("Turn already active");
        if (!impl_->native && (compress || text.empty()))
            return std::unexpected("External CLI requires a text prompt");
        impl_->active = true;
    }
    Json params = {{"threadId", impl_->thread}};
    bool drain = text.empty();
    if (!drain)
        params["input"] = input(std::move(text));
    if (!effort.empty())
        params["effort"] = effort;
    auto result = impl_->acp
                      ? impl_->exchange("session/prompt",
                                        {{"sessionId", impl_->thread}, {"prompt", params["input"]}}, true)
                      : impl_->exchange(compress ? "icarus/compress"
                                        : drain  ? "icarus/drain"
                                                 : "turn/start",
                                        params, true);
    std::lock_guard lock(impl_->mutex);
    impl_->active = impl_->cancel = false;
    impl_->steers.clear();
    return result;
}
void AppSession::interrupt() {
    std::lock_guard lock(impl_->mutex);
    impl_->cancel = true;
    impl_->ready.notify_one();
}
bool AppSession::steer(std::string text) {
    std::lock_guard lock(impl_->mutex);
    if (impl_->acp || !impl_->active || impl_->cancel)
        return false;
    impl_->steers.push_back(std::move(text));
    impl_->ready.notify_one();
    return true;
}
} // namespace workbench
