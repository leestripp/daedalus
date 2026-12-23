#include <daedalus/GoalRunner.h>
#include <daedalus/CliAgents.h>
#include <daedalus/default_paths.h>
#include <daedalus/model_discovery.h>
#include <daedalus/types/HistoryEntry.h>
#include <workbench/DesktopActions.h>
// SPDX-License-Identifier: BSL-1.0
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <csignal>
#include <daedalus/Agent.h>
#include <daedalus/AgentSink.h>
#include <daedalus/paths.h>
#include <daedalus/settings.h>
#include <daedalus/types/AgentStats.h>
#include <daedalus/types/BaseTool.h>
#include <daedalus/types/SkillInfo.h>
#include <daedalus/types/ThinkingLevel.h>
#include <daedalus/types/ToolInfo.h>
#include <fcntl.h>
#include <iostream>
#include <iterator>
#include <map>
#include <thread>
#include <unistd.h>

namespace {
using namespace daedalus;
using nlohmann::json;
namespace fs = std::filesystem;

// The protocol descriptor must never reach tool children. Redirect incidental
// stdout (including inherited helper output) away from the JSONL stream.
struct Channel final : AgentSink {
    int fd;
    explicit Channel(int out) : fd(out) {}
    std::mutex output, gates;
    std::condition_variable wake;
    std::map<int, std::optional<json>> pending;
    int sequence = 0;
    std::atomic<bool> cancelled{false};
    std::atomic<int> turn{0};
    std::string thread_id = "workspace";

    void send(const json &message) {
        auto line = message.dump(-1, ' ', false, json::error_handler_t::replace) + "\n";
        std::lock_guard lock(output);
        for (size_t off = 0; off < line.size();) {
            auto n = write(fd, line.data() + off, line.size() - off);
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0)
                return;
            off += n;
        }
    }
    void event(std::string_view method, json p) {
        p["threadId"] = thread_id;
        if (!p.contains("turnId"))
            p["turnId"] = std::to_string(turn.load());
        send({{"method", method}, {"params", p}});
    }
    void on_assistant_delta(std::string_view text) noexcept override {
        event("item/agentMessage/delta", {{"itemId", "assistant"}, {"delta", text}});
    }
    void publish_stats() {
        const auto* agent = current.load();
        if (!agent) return;
        const auto st = agent->stats();
        event("icarus/stats", {{"iteration", st.iteration},
                               {"max_iterations", st.max_iterations},
                               {"response_tokens", st.response_tokens ? json(*st.response_tokens) : json(nullptr)},
                               {"cache_read", st.cache_read ? json(*st.cache_read) : json(nullptr)},
                               {"prompt_tokens", st.prompt_tokens},
                               {"completion_tokens", st.completion_tokens},
                               {"total_tokens", st.total_tokens},
                               {"cached_tokens", st.cached_tokens},
                               {"max_context_size", st.max_context_size},
                               {"message_count", st.message_count},
                               {"completed_tool_calls", st.completed_tool_calls},
                               {"failed_tool_calls", st.failed_tool_calls},
                               {"active_skill_names", st.active_skill_names},
                               {"loaded_mcp_servers", st.loaded_mcp_servers},
                               {"cache_status", st.cache_status}});
    }
    void on_tool_call(std::string_view name, std::string_view id, const json &args) noexcept override {
        publish_stats();
        event("item/started", {{"item", {{"type", "tool"}, {"id", id}, {"name", name}, {"args", args}}}});
    }
    void on_tool_progress(std::string_view name, std::string_view id, const json &data) noexcept override {
        event("icarus/progress", {{"name", name}, {"itemId", id}, {"progress", data}});
    }
    // §Goals (2026-12-23) Refresh reads a published copy while the
    // worker owns GoalRunner. Never touch its book on the reader thread.
    std::mutex goal_mutex;
    json goal_state;
    void publish_goals(const json& state, bool notify = false) {
        std::lock_guard lock(goal_mutex);
        goal_state = state;
        if (notify)
            event("icarus/goals", {{"state", goal_state}});
    }
    void refresh_goals() {
        std::lock_guard lock(goal_mutex);
        if (goal_state.is_object())
            event("icarus/goals", {{"state", goal_state}});
    }
    void on_tool_result(std::string_view name, std::string_view id, const json &data) noexcept override {
        if ((name == "create_goal" || name == "get_goal" || name == "update_goal") && data.contains("goal")) {
            std::lock_guard lock(goal_mutex);
            if (goal_state.is_object()) {
                goal_state["goal"] = data.at("goal");
                event("icarus/goals", {{"state", goal_state}});
            }
        }
        event("item/completed",
              {{"item", {{"type", "tool"}, {"id", id}, {"name", name}, {"result", data}}}});
    }
    void on_error(ErrorKind, std::string_view message, bool retry) noexcept override {
        event("error", {{"error", {{"message", message}}}, {"willRetry", retry}});
    }
    std::atomic<Agent *> current{nullptr};
    void on_state_change(AgentState, AgentState state) noexcept override {
        const auto *agent = current.load();
        event("icarus/state", {{"verifier", agent && agent->verifier_active()},
                               {"compressing", state == AgentState::Compressing}});
    }
    void on_compaction(size_t before, size_t after) noexcept override {
        event("icarus/compacted", {{"before", before}, {"after", after}});
    }
    void on_turn_requested(std::string_view source) noexcept override {
        event("icarus/pending", {{"source", source}});
    }
    void stop() {
        std::lock_guard lock(gates);
        cancelled = true;
        wake.notify_all();
    }
    void on_background_process_completed(std::string_view process, const json &result) noexcept override {
        event("icarus/background", {{"process", process}, {"result", result}});
    }
    void on_command_auto_approved(std::string_view command, ApprovalSource source) noexcept override {
        event("icarus/approved", {{"command", command}, {"source", source}});
    }
    json request(const std::string &method, json params) {
        std::unique_lock lock(gates);
        if (cancelled)
            return nullptr;
        const int id = ++sequence;
        pending[id] = std::nullopt;
        params["threadId"] = thread_id;
        params["turnId"] = std::to_string(turn.load());
        send({{"method", method}, {"id", id}, {"params", params}});
        wake.wait(lock, [&] { return cancelled || pending.at(id).has_value(); });
        json result = cancelled ? json(nullptr) : pending.at(id).value_or(json(nullptr));
        pending.erase(id);
        return result;
    }
    bool request_command_approval(std::string_view command) override {
        auto result = request("item/commandExecution/requestApproval", {{"command", command}});
        return result.is_object() && result.contains("decision") && result["decision"] == "accept";
    }
    void answer(const json &msg) {
        std::lock_guard lock(gates);
        if (!msg.at("id").is_number_integer())
            return;
        auto it = pending.find(msg.at("id").get<int>());
        if (it != pending.end() && !it->second.has_value()) {
            it->second = msg.value("result", json(nullptr));
            wake.notify_all();
        }
    }
};

// Host extensions stay in the parent. Only named, explicitly advertised
// tools can be invoked through the private channel.
class DesktopTool final : public daedalus::BaseTool {
    std::weak_ptr<Channel> parent;
    json definition;

  public:
    DesktopTool(std::shared_ptr<Channel> c, json schema) : parent(c), definition(std::move(schema)) {}
    std::string get_name() const override { return definition.at("function").at("name"); }
    std::string get_description() const override { return definition.at("function").at("description"); }
    json get_definition() const override { return definition; }
    json execute(const json &args, HostToolContext &) override {
        if (auto c = parent.lock()) {
            auto result = c->request("icarus/hostTool", {{"name", get_name()}, {"args", args}});
            if (result.is_object())
                return result;
        }
        return {{"status", "error"}, {"error", "Host tool unavailable"}};
    }
};

struct Server {
    std::shared_ptr<Channel> channel;
    std::unique_ptr<Agent> agent;
    std::unique_ptr<GoalRunner> goals;
    std::jthread worker;
    std::atomic<bool> busy{false};
    bool initialized = false;
    bool thread_goal_events = false;
    json thread_goal(json goal) const {
        if (goal.is_object()) {
            goal["threadId"] = channel->thread_id;
            if (!goal.contains("tokenBudget"))
                goal["tokenBudget"] = nullptr;
        }
        return goal;
    }
    std::string source = "user";
    explicit Server(int fd) : channel(std::make_shared<Channel>(fd)) {}
    ~Server() {
        channel->stop();
        if (agent)
            agent->cancel();
        if (worker.joinable())
            worker.join();
        if (agent)
            agent->shutdown();
        channel->current = nullptr;
    }
    void run(std::string text, bool compress) {
        std::string status = "completed", error;
        try {
            if (compress) {
                auto outcome = agent->compress_context();
                if (outcome != CompressResult::Compressed && outcome != CompressResult::Deferred) {
                    status = "failed";
                    error = std::string("Compression: ") + daedalus::to_string(outcome);
                }
            } else {
                if (!text.empty())
                    agent->submit_user_message(std::move(text), {}, source);
                if (!channel->cancelled)
                    goals->run_one_turn();
            }
            if (channel->cancelled || agent->state() == AgentState::Cancelled) {
                agent->clear_pending_messages();
                status = "interrupted";
            } else if (agent->state() == AgentState::Error || agent->turn_had_terminal_error())
                status = "failed";
            if (status != "completed")
                agent->clear_steer_messages();
        } catch (const std::exception &e) {
            status = "failed";
            error = e.what();
        }
        json turn = {{"id", std::to_string(channel->turn.load())}, {"status", status}};
        if (!error.empty())
            turn["error"] = {{"message", error}};
        if (status != "completed" && goals->pending())
            (void)goals->command("pause");
        if (auto state = goals->command("status"); state && !state->at("goal").is_null()) {
            channel->publish_goals(*state, true);
            if (thread_goal_events)
                channel->event("thread/goal/updated", {{"threadId", channel->thread_id}, {"turnId", turn["id"]},
                                                        {"goal", thread_goal(state->at("goal"))}});
            turn["goalPending"] = status == "completed" && goals->pending();
        }
        channel->publish_stats();
        busy = false;
        channel->event("turn/completed", {{"turn", turn}});
        if (status == "completed" && (agent->verifier_active()
                ? agent->pending_background_steer_count() != 0
                : agent->pending_count() || agent->pending_steer_count()))
            channel->on_turn_requested("trigger:pending");
    }
    void dispatch(const json &msg) {
        auto id = msg.value("id", json(nullptr));
        if (!msg.contains("method")) {
            if (!id.is_null())
                channel->answer(msg);
            return;
        }
        auto method = msg.at("method").get<std::string>();
        if (id.is_null()) {
            if (method == "icarus/goals/refresh" && goals)
                channel->refresh_goals();
            return;
        }
        auto p = msg.value("params", json::object());
        auto reply = [&](json r) { channel->send({{"id", id}, {"result", r}}); };
        auto fail = [&](std::string message, int code = -32602) {
            channel->send({{"id", id}, {"error", {{"code", code}, {"message", message}}}});
        };
        if (method == "initialize") {
            if (initialized)
                return fail("Already initialized");
            initialized = true;
            return reply({{"userAgent", "icarus/" ICARUS_VERSION}, {"protocolVersion", 1}});
        }
        if (!initialized)
            return fail("Initialize first");
        auto &db = SettingsStore::instance();
        if (method == "icarus/history" || method == "icarus/clear") {
            if (agent)
                return fail("Close the current thread first");
            auto root = fs::canonical(p.at("cwd").get<std::string>());
            if (!fs::is_directory(root))
                return fail("Invalid workspace");
            const auto branch = p.value("branch", "");
            if (!branch.empty() && (!branch.starts_with("fork-") || !is_valid_agent_name(branch)))
                return fail("Invalid branch");
            json rows = json::array();
            if (method == "icarus/history") {
                std::ranges::transform(Agent::read_history_snapshot(root, branch),std::back_inserter(rows),[](const auto &entry){
                    return json{{"role", entry.role},{"content", entry.content},
                                {"source", entry.source},{"received_at", entry.received_at}};
                });
            } else {
                std::vector<fs::path> dirs{resolve_agent_dir(root, branch)};
                fs::remove(dirs.front() / "goals.json");
                if (branch.empty()) dirs.push_back(root / ".daedalus");
                for (const auto &dir : dirs) {
                    for (auto suffix : {"", ".tmp", ".crash"})
                        fs::remove(dir / (std::string("messages.json") + suffix));
                    if (fs::exists(dir / "daedalus.db"))
                        SettingsStore::for_home(dir).delete_messages_json("default");
                }
            }
            return reply({{"entries", rows}});
        }
        if (method == "icarus/discover") {
            auto provider = db.get_provider(p.at("provider").get<std::string>());
            if (!provider || !icarus_provider(provider->name, provider->host, provider->plugin))
                return fail("Unknown local provider");
            auto key = provider->api_key;
            if (key.starts_with("${") && key.ends_with("}")) {
                auto value = std::getenv(key.substr(2, key.size() - 3).c_str());
                key = value ? value : "";
            }
            auto result = discover_models(provider->host, key, provider->discovery_endpoint);
            if (!result.success)
                return fail(result.error_message);
            json rows = json::array();
            std::ranges::transform(result.models,std::back_inserter(rows),[](const auto &model){
                return json{{"id", model.id}, {"context_length", model.context_length}};
            });
            return reply({{"models", rows}});
        }
        if (method == "model/list") {
            json models = json::array();
            const auto preferred = db.get_default_model_name();
            for (const auto &m : db.list_models()) {
                json efforts = json::array();
                std::ranges::transform(db.supported_thinking_levels_for_model(m.name),std::back_inserter(efforts),
                    [](auto level){ return json{{"reasoningEffort", to_string(level)}}; });
                models.push_back({{"id", m.name},
                                  {"model", m.name},
                                  {"displayName", m.model_id},
                                  {"provider", m.provider},
                                  {"isDefault", preferred == m.name},
                                  {"supportedReasoningEfforts", efforts}});
            }
            return reply({{"data", models}, {"nextCursor", nullptr}});
        }
        if (method == "thread/start") {
            if (agent)
                return fail("One workspace per process");
            AgentConfig cfg;
            cfg.project_root = fs::canonical(p.at("cwd").get<std::string>());
            if (!fs::is_directory(cfg.project_root))
                return fail("Invalid workspace");
            cfg.agent_name = p.value("branch", "");
            if (!cfg.agent_name.empty() && (!cfg.agent_name.starts_with("fork-") ||
                !is_valid_agent_name(cfg.agent_name) ||
                !fs::is_directory(resolve_agent_dir(cfg.project_root, cfg.agent_name))))
                return fail("Invalid Icarus fork");
            cfg.model_name = p.value("model", db.get_default_model_name());
            auto model = db.resolve_model(cfg.model_name);
            if (!model || !icarus_provider(model->provider, model->host, model->plugin))
                return fail("Select a local Icarus model or switch CLI agents");
            cfg.max_context_size = model->max_context_size;
            cfg.temperature = model->temperature;
            cfg.session_id =
                "icarus-" + std::to_string(std::hash<std::string>{}(cfg.project_root.string())) + cfg.agent_name;
            cfg.user_agent = "daedalus-icarus/" ICARUS_VERSION;
            cfg.auto_approve = p.value("autoApprove", false);
            cfg.verification_enabled = db.get_bool("verification_enabled", false);
            cfg.system_prompt = p.value("systemPrompt", "");
            const auto thinking = p.value("thinking", "Default");
            cfg.thinking_level = thinking_level_from_string(thinking);
            const auto levels = db.supported_thinking_levels_for_model(cfg.model_name);
            if (cfg.thinking_level == ThinkingLevel::Default && thinking != "Default" &&
                thinking != "default")
                return fail("Unknown thinking level");
            if (cfg.thinking_level != ThinkingLevel::Default &&
                std::ranges::find(levels, cfg.thinking_level) == levels.end())
                return fail("Unsupported thinking level for this model");
            cfg.skills_dirs = {Paths::global().global_skills_dir()};
            cfg.mcp_enabled = p.value("mcp", true);
            cfg.tools_disabled = p.value("disabledTools", std::set<std::string>{});
            if (p.contains("desktopMcpSocket")) {
                auto socket = p.at("desktopMcpSocket").get<std::string>();
                if (!socket.starts_with("/tmp/monkeybyte-mcp-") || !socket.ends_with("/rpc") ||
                    socket.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789", 20)
                        != socket.size() - 4)
                    return fail("Invalid desktop MCP endpoint");
                cfg.session_mcp = AgentConfig::SessionMcp{
                    "monkeybyte", "/proc/" + std::to_string(getppid()) + "/exe", {"--desktop-mcp", socket}};
                cfg.tools_disabled.insert({"vault", "brain", "web_search", "web_fetch"});
            }
            cfg.skills_disabled = p.value("disabledSkills", std::set<std::string>{});
            for (const auto &s : db.list_mcp_servers())
                if (!s.enabled)
                    cfg.mcp_servers_disabled.insert(s.name);
            cfg.max_agent_iterations = db.get_max_agent_iterations();
            cfg.max_tool_result_size = db.get_max_tool_result_size();
            cfg.max_request_size = db.get_max_request_size();
            cfg.max_response_size = db.get_max_response_size();
            auto next = std::make_unique<Agent>(cfg, channel);
            next->initialize();
            next->set_remember_approvals(false);
            source = p.value("source", "user");
            if (!source.starts_with("user:"))
                source = "user";
            for (const auto &def : p.value("hostTools", json::array())) {
                const auto name = def.at("function").at("name").get<std::string>();
                if (name != "app_ui_control" && name != "web_fetch" && name != "brain" && name != "vault" &&
                    name != "web_search" && !workbench::desktop_action(name))
                    return fail("Unsupported desktop tool");
                next->register_tool(std::make_unique<DesktopTool>(channel, def));
            }
            agent = std::move(next);
            goals = std::make_unique<GoalRunner>(*agent);
            if (auto state = goals->command("status"))
                channel->publish_goals(*state, p.value("liveGoals", false));
            channel->current = agent.get();
            json tools = json::array(), skills = json::array();
            auto describe = [](const auto &entry) {
                return json{{"name", entry.name}, {"description", entry.description}};
            };
            std::ranges::transform(agent->list_tools(), std::back_inserter(tools), describe);
            std::ranges::transform(agent->list_skills(), std::back_inserter(skills), describe);
            channel->event("icarus/catalog", {{"tools", tools},
                                              {"skills", skills},
                                              {"mcp", agent->mcp_configured_servers()},
                                              {"plugin", agent->active_provider_plugin()}});
            return reply({{"thread", {{"id", channel->thread_id}}},
                          {"model", cfg.model_name},
                          {"thinking", to_string(cfg.thinking_level)},
                          {"cwd", cfg.project_root.string()}});
        }
        if (!agent || p.value("threadId", "") != channel->thread_id)
            return fail("Invalid thread");
        if (method == "thread/goal/get" || method == "thread/goal/set" || method == "thread/goal/clear") {
            if (busy)
                return fail("Wait for the turn to finish or press Stop");
            if (worker.joinable())
                worker.join();
            auto state = goals->command("status");
            if (!state)
                return fail(state.error());
            thread_goal_events = true;
            if (method == "thread/goal/get")
                return reply({{"goal", thread_goal(state->at("goal"))}});
            if (!p.contains("origin") || p["origin"] != "user")
                return fail("Goal mutations require user origin");
            if (method == "thread/goal/clear") {
                if (state->at("goal").is_null())
                    return reply({{"cleared", false}});
                auto cleared = goals->command("clear");
                if (!cleared)
                    return fail(cleared.error());
                channel->publish_goals(*cleared);
                reply({{"cleared", true}});
                return channel->event("thread/goal/cleared", {{"threadId", channel->thread_id}});
            }
            auto changed = goals->set_goal(p);
            if (!changed)
                return fail(changed.error());
            channel->publish_goals(*changed);
            auto goal = thread_goal(changed->at("goal"));
            reply({{"goal", goal}, {"goalPending", goals->pending()}});
            return channel->event("thread/goal/updated", {{"threadId", channel->thread_id},
                                                          {"turnId", nullptr}, {"goal", goal}});
        }
        if (method == "icarus/goal") {
            if (busy)
                return fail("Wait for the turn to finish or press Stop");
            if (worker.joinable())
                worker.join();
            auto result = goals->command(p.value("command", "status"));
            if (!result)
                return fail(result.error());
            channel->publish_goals(*result);
            (*result)["goalPending"] = goals->pending();
            return reply(*result);
        }
        if (method == "icarus/fork") {
            if (busy) return fail("Wait for the turn to finish");
            if (worker.joinable()) worker.join();
            auto branch = agent->fork_history();
            if (branch.empty()) return fail("Cannot fork an empty or unsaved conversation");
            return reply({{"branch", branch}});
        }
        if (method == "turn/interrupt" || method == "turn/steer") {
            if (!busy || p.value(method == "turn/steer" ? "expectedTurnId" : "turnId", "") !=
                             std::to_string(channel->turn.load()))
                return fail("Turn is no longer active");
            if (method == "turn/interrupt") {
                channel->stop();
                agent->cancel();
                return reply(json::object());
            }
        }
        if (method != "turn/start" && method != "turn/steer" && method != "icarus/drain" &&
            method != "icarus/compress")
            return fail("Unknown method", -32601);
        std::string text;
        if (method != "icarus/drain" && method != "icarus/compress") {
            const auto &input = p.at("input");
            if (!input.is_array() || input.size() != 1 || input[0].value("type", "") != "text")
                return fail("Expected one text input");
            text = input[0].at("text").get<std::string>();
            if (text.empty())
                return fail("Empty input");
        }
        if (method == "turn/steer") {
            // Daedalus defers user guidance until the next worker cycle.
            agent->submit_steer_message(text, source);
            return reply({{"turnId", p["expectedTurnId"]}});
        }
        if (busy)
            return fail("Turn already active");
        if (worker.joinable())
            worker.join();
        // §Router (2026-12-14): a regular send can consume a queued
        // completion before its wake arrives. An empty drain is a no-op.

        channel->cancelled = false;
        const auto tid = std::to_string(++channel->turn);
        busy = true;
        reply({{"turn", {{"id", tid}, {"status", "inProgress"}}}});
        worker =
            std::jthread([this, text, compress = method == "icarus/compress"] { run(text, compress); });
    }
};
} // namespace

int run_app_server() {
    std::signal(SIGPIPE, SIG_IGN);
    int fd = fcntl(STDOUT_FILENO, F_DUPFD_CLOEXEC, 3);
    if (fd < 0 || dup2(STDERR_FILENO, STDOUT_FILENO) < 0)
        return 1;
    Server server(fd);
    for (std::string line; std::getline(std::cin, line);) {
        if (line.size() > 32 * 1024 * 1024)
            return 1;
        auto msg = json::parse(line, nullptr, false);
        try {
            if (msg.is_object()) {
                server.dispatch(msg);
                continue;
            }
        } catch (const std::exception &) {
        }
        server.channel->send({{"id", msg.is_object() ? msg.value("id", json(nullptr)) : json(nullptr)},
                              {"error",
                               {{"code", msg.is_discarded() ? -32700 : -32602},
                                {"message", "Invalid request or session configuration"}}}});
    }
    return 0;
}
