// SPDX-License-Identifier: BSL-1.0
#include "KimiServer.h"
#include "OpenCodeServer.h"
#include <workbench/Goals.h>
#include <algorithm>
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
    std::unique_ptr<KimiServer> kimi;
    std::unique_ptr<OpenCodeServer> opencode;
    std::string relay;
    std::unique_ptr<Goals> goals;
    std::string kimi_start;
    Goals& goal_book() {
        if (!goals) {
            if (thread.empty() || thread.size() > 200 ||
                thread.find_first_not_of(
                    "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != thread.npos)
                throw std::runtime_error("Invalid goal thread ID");
            auto path = std::filesystem::path(field(options, "cwd")) / ".daedalus" / "goals" /
                        (kimi ? "kimi" : "codex") / (thread + ".json");
            goals = std::make_unique<Goals>(path);
        }
        return *goals;
    }
    void publish_goal(const Json& g) {
        auto state = goal_book().observe(g);
        if (!state)
            throw std::runtime_error(state.error());
        if (cb.event)
            cb.event("goals/state", *state);
    }

    explicit Impl(Callbacks c) : cb(std::move(c)) {}
    pid_t child = -1;
    int fd = -1;
    int sequence = 0;
    int limits_request = 0;
    std::chrono::steady_clock::time_point next_limits{};
    std::jthread reader;
    std::mutex mutex;
    std::condition_variable ready;
    std::deque<std::pair<Json, size_t>> frames;
    std::deque<std::string> steers;
    std::string thread, failure;
    Json options;
    bool refresh_requested = false;
    bool wake_on_goal = false;
    bool accepting_steers = false;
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
                std::unique_lock lock(mutex);
                bool notify = wake_on_goal && field(msg, "method") == "turn/started";
                if (notify)
                    wake_on_goal = false;
                buffered += size;
                if (buffered > limit || frames.size() > 32768)
                    return "Agent event backlog exceeded";
                frames.emplace_back(std::move(msg), size);
                ready.notify_one();
                lock.unlock();
                if (notify && cb.pending)
                    cb.pending();
            }
            line.erase(0, start);
        }
    }
    bool send_frame(Json msg) {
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
    Result exchange(std::string method, Json params, bool running = false, bool* missing_thread = nullptr) {
        const bool compact = method == "thread/compact/start";
        // Codex creates goal turns itself. Adopt the server's ID without
        // resending the prompt or losing approval and interrupt routing.
        const bool adopt = method == "goal/wait";
        {
            std::lock_guard lock(mutex);
            if (cancel)
                return std::unexpected("Cancelled before sending request");
        }
        // §Usage 2026-12-15. Multiplex the optional quota read on the same
        // connection. A missing response must never hold up a turn.
        if (running && !native && !relay.empty() && std::chrono::steady_clock::now() >= next_limits) {
            limits_request = ++sequence;
            next_limits = std::chrono::steady_clock::now() + 60s;
            send_frame({{"id", limits_request}, {"method", "account/rateLimits/read"},
                        {"params", {{"excludeResetCreditDetails", true}}}});
        }
        int id = ++sequence;
        if (!adopt && !send_frame({{"id", id}, {"method", method}, {"params", params}}))
            return std::unexpected("Cannot write to agent");
        std::string turn, review_text;
        Json review_exit;
        if (adopt)
            id = -1;
        bool interrupted = false;
        const auto timeout = adopt ? 5s : method == "account/rateLimits/read" ? 2s : 40s;
        auto deadline = std::chrono::steady_clock::now() + timeout;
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
                send_frame({{"id", ++sequence},
                            {"method", "turn/interrupt"},
                            {"params", {{"threadId", thread}, {"turnId", turn}}}});
                continue;
            }
            if (adopt && turn.empty() && frames.empty() && std::chrono::steady_clock::now() > deadline) {
                wake_on_goal = true;
                return Json{{"status", "completed"}, {"waiting", true}};
            }
            if ((turn.empty() || interrupted) && std::chrono::steady_clock::now() > deadline)
                return std::unexpected("Agent response timed out");
            if (!compact && !steers.empty() && !turn.empty() && !interrupted) {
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
            if (native && refresh_requested && !interrupted) {
                refresh_requested = false;
                lock.unlock();
                if (!send_frame({{"method", "icarus/goals/refresh"}}))
                    return std::unexpected("Could not refresh goals");
                continue;
            }
            if (frames.empty()) {
                if (!failure.empty())
                    return std::unexpected(failure);
                ready.wait_for(lock, 100ms);
                continue;
            }
            auto next = frames.begin();
            // A Codex goal can start before the set acknowledgement arrives.
            // Preserve that turn (including approvals) for the adopting drain.
            if (method == "thread/goal/set" && field(next->first, "method") == "turn/started") {
                next = std::find_if(next, frames.end(), [id](const auto& frame) {
                    const auto& msg = frame.first;
                    return !msg.contains("method") && msg.contains("id") && msg.at("id") == id;
                });
                if (next == frames.end()) {
                    if (!failure.empty()) return std::unexpected(failure);
                    ready.wait_for(lock, 100ms);
                    continue;
                }
            }
            Json f = std::move(next->first);
            buffered -= next->second;
            frames.erase(next);
            lock.unlock();
            auto name = field(f, "method");
            if (name.empty()) {
                if (limits_request && f["id"] == limits_request) {
                    if (cb.event && f["result"].is_object())
                        cb.event("account/rateLimits/updated", f["result"]);
                    continue;
                }
                if (f.contains("error") && !f["error"].is_null()) {
                    auto message = field(f["error"], "message");
                    if (f["id"] == id) {
                        if (missing_thread && method == "thread/read" && f["error"].contains("code") &&
                            f["error"]["code"] == -32600 && !field(params, "threadId").empty() &&
                            message == "thread not loaded: " + field(params, "threadId"))
                            *missing_thread = true;
                        return std::unexpected(message.empty() ? "Request rejected" : message);
                    }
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
                if (compact)
                    continue; // Codex announces the compaction turn separately.
                turn = field(f["result"]["turn"], "id");
                if (turn.empty())
                    return std::unexpected("Missing turn ID");
                continue;
            }
            auto &p = f["params"];
            if (!p.is_object())
                continue;
            auto tid = field(p, "threadId");
            auto current = field(p, "turnId");
            if (current.empty() && p.contains("turn"))
                current = field(p["turn"], "id");
            if (!native && tid == thread &&
                (name == "thread/goal/updated" || name == "thread/goal/cleared")) {
                if (running)
                    publish_goal(name == "thread/goal/cleared" ? Json(nullptr) : p.at("goal"));
                if (adopt && turn.empty() && !goal_book().active())
                    return Json{{"status", "completed"}};
                continue;
            }
            if (native && name == "icarus/goals" && cb.event) {
                cb.event("goals/state", p.at("state"));
                continue;
            }
            if ((compact || adopt) && turn.empty() && name == "turn/started" && tid == thread)
                turn = current;
            bool matches = running && tid == thread && (current.empty() || current == turn);
            if (f.contains("id")) {
                // §Router (2026-12-14): reverse requests require an acknowledged turn.
                matches = matches && !turn.empty() && current == turn;
                Json reply = {{"id", f["id"]}};
                if (!native && name == "mcpServer/elicitation/request") {
                    // §CLI 2026-12-15. Only handle simple yes/no forms from this
                    // session's own MCP service. Never synthesize form fields.
                    const auto schema = p.value("requestedSchema", Json::object());
                    bool confirmation = field(p, "mode") == "form" && schema.is_object() &&
                                        schema.value("properties", Json::object()).empty() &&
                                        schema.value("required", Json::array()).empty();
                    bool ok = matches && !interrupted && !relay.empty() && confirmation &&
                              field(p, "serverName") == "monkeybyte" && cb.approve &&
                              cb.approve("Codex • MonkeyByte MCP\n" + field(p, "message"));
                    reply["result"] = {{"action", ok ? "accept" : "decline"},
                                       {"content", ok ? Json::object() : Json(nullptr)}};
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
            if (!native && name == "account/rateLimits/updated") {
                if (cb.event) cb.event(name, p);
                continue;
            }
            if (!matches)
                continue;
            // §Review 2026-12-17. Codex can deliver the same review as
            // streamed assistant text and again when leaving review mode.
            if (method == "review/start") {
                if (name == "item/agentMessage/delta")
                    review_text += field(p, "delta");
                if (name == "item/completed" && p.contains("item")) {
                    const auto& item = p.at("item");
                    const auto type = field(item, "type");
                    if (type == "agentMessage" && !field(item, "text").empty())
                        review_text = field(item, "text");
                    if (type == "exitedReviewMode") {
                        review_exit = std::move(p);
                        continue;
                    }
                }
            }
            if (!turn.empty() && name == "turn/completed") {
                if (current.empty())
                    return std::unexpected("Missing completed turn ID");
                if (field(p["turn"], "status").empty())
                    return std::unexpected("Missing final status");
                if (cb.event && !review_exit.is_null() &&
                    field(review_exit.at("item"), "review") != review_text)
                    cb.event("item/completed", review_exit);
                return p["turn"];
            }
            if (cb.event)
                cb.event(name, p);
        }
    }
    Result read(const std::string &id, const std::string &cwd, bool history, bool* missing = nullptr) {
        auto data = exchange("thread/read", {{"threadId", id}, {"includeTurns", history}}, false, missing);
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
        if (driver.protocol == Protocol::Kap) {
            kimi = std::make_unique<KimiServer>(cb, desktop);
            return kimi->start(driver.command, relay);
        }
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
        if (!native && !relay.empty()) {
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

// Normalize discovery for the desktop. "id" is the CLI selection key,
// "label" is presentation only. Never infer capabilities from a model name.
AppSession::Result AppSession::catalog(std::string_view id, const std::string &workspace, Json* limits) {
    const auto *driver = cli_agent(id);
    if (!driver)
        return std::unexpected("Unknown CLI agent");
    Json rows = Json::array();
    if (driver->protocol == Protocol::OpenCode) {
        if (workspace.empty()) return rows;
        AppSession session({});
        OpenCodeServer server(session.impl_->cb,session.impl_->desktop);
        auto started=server.start(workspace,{});
        if (!started) return started;
        return server.catalog();
    }
    if (driver->protocol == Protocol::Kap) {
        if (workspace.empty())
            return rows;
        AppSession session({});
        auto started = session.impl_->launch(*driver);
        if (!started)
            return started;
        auto result = session.impl_->kimi->catalog();
        if (result && limits) *limits = session.impl_->kimi->limits();
        return result;
    }
    auto list = models(driver->protocol == Protocol::Codex, limits);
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

AppSession::Result AppSession::models(bool codex, Json* limits) {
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
        if (cursor.empty()) {
            if (codex && limits) {
                auto result = session.impl_->exchange("account/rateLimits/read", {{"excludeResetCreditDetails", true}});
                if (result) *limits = std::move(*result);
            }
            return models;
        }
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

AppSession::Result AppSession::open_cli(std::string_view id, Json params, bool recover_missing_codex) {
    auto driver = cli_agent(id);
    if (!driver)
        return std::unexpected("Unknown CLI agent");
    const bool codex = driver->protocol == Protocol::Codex;
    if (params.contains("desktopMcpTools")) {
        if (!impl_->desktop.start(params.at("desktopMcpTools")))
            return std::unexpected("Desktop bridge failed");
        params.erase("desktopMcpTools");
        impl_->relay = std::filesystem::read_symlink("/proc/self/exe").string();
        // §Desktop 2026-12-15. After an in-place upgrade Linux appends
        // " (deleted)" to the old path. Launch this window's matching relay.
        if (impl_->relay.ends_with(" (deleted)"))
            impl_->relay = "/proc/" + std::to_string(getpid()) + "/exe";
        if (driver->protocol == Protocol::Icarus)
            params["desktopMcpSocket"] = impl_->desktop.path;
    }
    if (driver->protocol == Protocol::OpenCode) {
        impl_->opencode=std::make_unique<OpenCodeServer>(impl_->cb,impl_->desktop);
        auto started=impl_->opencode->start(field(params,"cwd"),impl_->relay);
        if (!started) return started;
        auto result=impl_->opencode->open(params);
        if (result) impl_->thread=result->at("thread").at("id");
        return result;
    }
    auto r = impl_->launch(*driver);
    if (!r)
        return r;
    impl_->options = params;
    auto resume = params.contains("threadId");
    if (impl_->kimi) {
        auto result = impl_->kimi->open(params);
        if (result)
            impl_->thread = result->at("thread").at("id");
        return result;
    }
    if (resume) {
        bool missing = false;
        auto check = impl_->read(field(params, "threadId"), field(params, "cwd"), false, &missing);
        if (!check) {
            // §Codex (2026-12-22) A new thread can vanish before its first turn.
            // Never retry a submitted turn or bypass a workspace mismatch.
            if (!codex || !recover_missing_codex || !missing)
                return check;
            params.erase("threadId");
            impl_->options = params;
            resume = false;
        }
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

AppSession::Result AppSession::goal(std::string command) {
    if (impl_->opencode) return std::unexpected("This command is not available for OpenCode");
    if (impl_->thread.empty())
        return std::unexpected("No open session");
    if (impl_->native)
        return impl_->exchange("icarus/goal", {{"threadId", impl_->thread}, {"command", command}});
    auto& book = impl_->goal_book();
    // A local queue operation must never consume a server-started turn.
    if (command.starts_with("/goal next ") && book.active())
        return book.command(command);
    auto snapshot =
        impl_->kimi ? impl_->kimi->goal() : impl_->exchange("thread/goal/get", {{"threadId", impl_->thread}});
    if (!snapshot)
        return std::unexpected(snapshot.error());
    if (!impl_->kimi && !snapshot->contains("goal"))
        return std::unexpected("Unsupported Codex goal response");
    if (impl_->kimi && snapshot->is_null() && !book.current().is_null() &&
        book.current()["status"] == "complete")
        *snapshot = book.current();
    auto state = book.observe(impl_->kimi ? *snapshot : snapshot->at("goal"));
    if (!state)
        return state;
    bool run = false;
    auto result = book.command(std::move(command), [&](const std::string& action, const Json& g) -> Result {
        if (action == "time" || action == "limit" || (impl_->kimi && action == "budget"))
            return std::unexpected("This engine does not expose that budget control");
        run = action == "create" || action == "replace" || action == "resume" ||
              (action == "edit" && !book.active() && g["status"] == "active");
        if ((action == "create" || action == "replace") &&
            (g.contains("timeBudget") || g.contains("turnLimit") ||
             (impl_->kimi && g.contains("tokenBudget"))))
            return std::unexpected("This engine does not expose that budget control");
        if (impl_->kimi) {
            if (!book.current().is_null() && book.current()["status"] == "complete" && g.is_null())
                return Json(nullptr);
            if (action == "replace" && !book.current().is_null() && book.current()["status"] != "complete")
                return std::unexpected("Use Edit to keep progress or Cancel then Create in Kimi");
            auto changed = impl_->kimi->goal(action == "replace" ? "create" : action, g);
            if (changed && run && action != "resume")
                impl_->kimi_start = field(g, "objective");
            else if (changed && action != "edit")
                impl_->kimi_start.clear();
            return changed;
        }
        Json params = {{"threadId", impl_->thread}, {"origin", "user"}};
        if (g.is_null()) {
            auto cleared = impl_->exchange("thread/goal/clear", params);
            if (!cleared)
                return std::unexpected(cleared.error());
            if (!cleared->value("cleared", false))
                return std::unexpected("Goal was not cleared");
            return Json(nullptr);
        }
        if (action == "budget")
            params["tokenBudget"] = g.contains("tokenBudget") ? g.at("tokenBudget") : Json(nullptr);
        else if (action == "pause" || action == "resume")
            params["status"] = g.at("status");
        else {
            if (run && g.contains("tokenBudget"))
                params["tokenBudget"] = g.at("tokenBudget");
            params["objective"] = g.at("objective");
            params["status"] = g.at("status");
        }
        auto changed = impl_->exchange("thread/goal/set", params);
        if (!changed)
            return std::unexpected(changed.error());
        return changed->at("goal");
    });
    if (result)
        (*result)["goalPending"] = run && book.active();
    return result;
}

AppSession::Result AppSession::list_skills() {
    if (impl_->opencode) return std::unexpected("This command is not available for OpenCode");
    if (impl_->kimi) return impl_->kimi->skills();
    if (impl_->native) return std::unexpected("Use the Icarus session catalog");
    auto result = impl_->exchange("skills/list", {{"cwds", Json::array({impl_->options.at("cwd")})}});
    if (!result) return result;
    Json skills = Json::array();
    for (const auto& group : result->at("data"))
        for (const auto& skill : group.at("skills"))
            if (skill.value("enabled", true)) skills.push_back(skill);
    return Json{{"skills", std::move(skills)}};
}

AppSession::Result AppSession::fork_thread() {
    if (impl_->opencode) return std::unexpected("This command is not available for OpenCode");
    if (impl_->native)
        return impl_->exchange("icarus/fork", {{"threadId", impl_->thread}});
    Json params = impl_->options;
    params["threadId"] = impl_->thread;
    auto reply = impl_->kimi ? impl_->kimi->fork_session() : impl_->exchange("thread/fork", params);
    if (!reply) return reply;
    auto id = impl_->kimi ? field(*reply, "id") : field(reply->at("thread"), "id");
    std::error_code ec;
    if (id.empty() || id == impl_->thread ||
        !std::filesystem::equivalent(field(*reply, "cwd"), field(params, "cwd"), ec))
        return std::unexpected("Invalid fork or workspace mismatch");
    return Json{{"branch", id}};
}

AppSession::Result AppSession::turn(std::string text, bool compress, const std::string &effort,
                                    std::function<void()> on_active, bool review) {
    {
        std::lock_guard lock(impl_->mutex);
        if (impl_->thread.empty())
            return std::unexpected("No open thread");
        if (impl_->active)
            return std::unexpected("Turn already active");
        if (review && (impl_->native || impl_->kimi || compress || !text.empty()))
            return std::unexpected("Review requires a dedicated Codex turn");
        if (!impl_->native && !compress && !review && text.empty() && !impl_->goals)
            return std::unexpected("External CLI requires a text prompt");
        impl_->wake_on_goal = false;
        impl_->active = true;
        impl_->accepting_steers = !compress;
    }
    struct Finish {
        Impl& driver;
        ~Finish() {
            std::lock_guard lock(driver.mutex);
            driver.active = driver.cancel = driver.accepting_steers = false;
            driver.steers.clear();
        }
    } finish{*impl_};
    if (impl_->opencode) {
        if (compress || review) return std::unexpected("This command is not available for OpenCode");
        if (on_active) on_active();
        return impl_->opencode->turn(text,impl_->mutex,impl_->cancel,impl_->steers,impl_->accepting_steers);
    }
    const bool already_complete = impl_->goals && impl_->goals->advance();
    if (on_active) on_active();
    Json params = {{"threadId", impl_->thread}};
    if (impl_->kimi && text.empty() && !compress)
        text = std::exchange(impl_->kimi_start, {});
    bool drain = text.empty();
    if (!drain)
        params["input"] = input(std::move(text));
    if (review)
        params["target"] = {{"type", "uncommittedChanges"}};
    if (!review && !compress && !effort.empty())
        params["effort"] = effort;
    Result result =
        impl_->kimi
            ? compress ? impl_->kimi->compact(impl_->mutex, impl_->cancel)
                       : impl_->kimi->turn(params["input"], impl_->mutex, impl_->cancel, impl_->steers)
            : impl_->exchange(review     ? "review/start"
                              : compress ? (impl_->native ? "icarus/compress" : "thread/compact/start")
                              : drain    ? (impl_->native ? "icarus/drain" : "goal/wait")
                                         : "turn/start",
                              params, true);
    if (result && impl_->kimi && result->value("goalChanged", false))
        impl_->goal_book();
    if (result && !impl_->native && !compress && !review && impl_->goals) {
        const auto& book = *impl_->goals;
        if (impl_->kimi && (book.active() || result->value("goalChanged", false))) {
            auto g = impl_->kimi->goal();
            if (!g)
                return std::unexpected(g.error());
            if (g->is_null() && result->value("goalComplete", false)) {
                auto created = field(*result, "goalCreated");
                if (!created.empty())
                    *g = Json{{"objective", created}, {"status", "complete"}};
                else if (book.active()) {
                    *g = book.current();
                    (*g)["status"] = "complete";
                    g->erase("tokensUsed");
                    g->erase("turnsUsed");
                    g->erase("timeUsedSeconds");
                }
            }
            impl_->publish_goal(*g);
        }
        if (result->value("status", "") == "completed" && !result->value("waiting", false)) {
            if (!already_complete && book.advance() && !(impl_->cb.interrupted && impl_->cb.interrupted())) {
                auto next = goal("start");
                if (!next)
                    return std::unexpected(next.error());
                if (impl_->cb.event)
                    impl_->cb.event("goals/state", *next);
            }
            if (book.active())
                (*result)["goalPending"] = true;
        }
    }
    return result;
}
void AppSession::refresh_goals() {
    std::lock_guard lock(impl_->mutex);
    impl_->refresh_requested = true;
    impl_->ready.notify_one();
}
void AppSession::interrupt() {
    std::lock_guard lock(impl_->mutex);
    impl_->cancel = true;
    impl_->ready.notify_one();
}
bool AppSession::steer(std::string text) {
    std::lock_guard lock(impl_->mutex);
    if (!impl_->active || !impl_->accepting_steers || impl_->cancel)
        return false;
    impl_->steers.push_back(std::move(text));
    impl_->ready.notify_one();
    return true;
}
} // namespace workbench
