#include <workbench/Goals.h>
#include <climits>
#include "monkeybyte/backend/ChatMedia.h"
#include "DesktopContext.h"
#include <workbench/DesktopActions.h>
#include "monkeybyte/backend/VaultBroker.h"
#include <workbench/SharedTools.h>
#include "monkeybyte/ui/chat/ChatController.h"
#include <workbench/ChatCommands.h>
#include "monkeybyte/ui/chat/ToolResultPolicy.h"

#include "monkeybyte/AppServices.h"
#include "monkeybyte/backend/Logger.h"
#include "monkeybyte/backend/ModelBridge.h"
#include "monkeybyte/ui/chat/AppUiTool.h"
#include "monkeybyte/ui/chat/WebFetchTool.h"
#include "monkeybyte/ui/UiGuard.h"

#include <workbench/default_paths.h>
#include <workbench/paths.h>
#include <workbench/settings.h>
#include <workbench/types/ErrorKind.h>

#include <glibmm/miscutils.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <nlohmann/json.hpp>
#include <unordered_map>

namespace monkeybyte {

using nlohmann::json;

namespace {

// §Router (2026-12-14): only the Icarus driver may inherit the selected
// auto-approve setting for terminal input. The loopback HTTP worker must
// never obtain that permission just because a chat turn is active.
thread_local bool terminal_auto_approve = false;


// Blocks the agent thread until the UI answers an approval prompt.
struct ApprovalGate {
    std::mutex mutex;
    std::condition_variable cv;
    bool answered = false;
    bool approved = false;
    bool cancelled = false;

    void respond(bool ok) {
        {
            std::lock_guard lock(mutex);
            answered = true;
            approved = ok;
        }
        cv.notify_all();
    }
    void cancel() {
        {
            std::lock_guard lock(mutex);
            cancelled = true;
        }
        cv.notify_all();
    }
    bool wait() {
        std::unique_lock lock(mutex);
        cv.wait(lock, [this] { return answered || cancelled; });
        return answered && approved && !cancelled;
    }
};

} // namespace

// CLI events → ChatController signals (design §10.1 vocabulary).
class PanelSink {
public:
    explicit PanelSink(ChatController& controller) : controller_(controller) {}

    void on_assistant_delta(std::string_view text) noexcept {
        controller_.text_delta.emit(std::string(text));
    }

    void on_tool_call(std::string_view name, std::string_view call_id,
                      const json& args) noexcept {
        // noexcept sink: any escape is std::terminate — catch and log.
        ui_guard("on_tool_call", [&] {
        ToolInfo t;
        t.id = call_id.empty() ? std::string(name) + "#" + std::to_string(next_seq_++)
                               : std::string(call_id);
        t.name = name;
        t.args = args.dump(2);
        t.status = "running";
        started_[t.id] = std::chrono::steady_clock::now();
        controller_.tool_started.emit(std::move(t));
        });
    }

    void on_tool_progress(std::string_view /*name*/, std::string_view call_id,
                          const json& progress) noexcept {
        ui_guard("on_tool_progress", [&] {
        ToolInfo t;
        t.id = call_id;
        std::string status = progress.value("stage", "");
        if (const auto msg = progress.value("message", ""); !msg.empty())
            status += (status.empty() ? "" : ": ") + msg;
        if (progress.contains("percent"))
            status += " (" + std::to_string(progress["percent"].get<int>()) + "%)";
        t.status = status.empty() ? "running" : status;

        // §7.3 — live output streaming: execute_bash forwards sanitised
        // stdout/stderr as {"stage":"output","output_chunk":"..."} events.
        // Keep a bounded tail per call so the card can show the command's
        // recent output while it runs.
        if (progress.value("stage", "") == "output") {
            if (const auto chunk = progress.value("output_chunk", ""); !chunk.empty()) {
                auto& acc = live_[t.id];
                acc += chunk;
                constexpr std::size_t kLiveCap = 8 * 1024;
                if (acc.size() > kLiveCap) {
                    acc.erase(0, acc.size() - kLiveCap);
                    // don't split a UTF-8 sequence at the cut point
                    while (!acc.empty() &&
                           (static_cast<unsigned char>(acc.front()) & 0xC0) == 0x80)
                        acc.erase(0, 1);
                }
                t.live_output = acc;
            }
        }
        controller_.tool_updated.emit(std::move(t));
        });
    }

    void on_tool_result(std::string_view name, std::string_view call_id,
                        const json& result) noexcept {
        ui_guard("on_tool_result", [&] {
        ToolInfo t;
        t.id = call_id;
        t.name = name;
        t.done = true;
        t.success = tool_result::succeeded(result);
        std::string body = result.dump(2);
        if (body.size() > 2000) { // §7.3
            body.resize(2000);
            body += " (truncated)";
        }
        t.result = body;

        // duration: done / done (450ms) / done (1.3s) (§7.3)
        long ms = -1;
        if (auto it = started_.find(t.id); it != started_.end()) {
            ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                     std::chrono::steady_clock::now() - it->second)
                     .count();
            started_.erase(it);
        }
        live_.erase(t.id); // drop the accumulated live-output tail
        // The daedalus stop tool carries a user-facing summary of the turn
        // (§7.3). Stash it — the turn epilogue emits it after the final
        // tool event so its bubble lands below every tool card.
        if (name == "stop") {
            if (const auto summary = result.value("summary", ""); !summary.empty())
                stop_summary_ = summary;
        }
        // §7.3 — tell_user carries a user-facing message: surface it as
        // its own assistant bubble instead of a raw-JSON tool card (the
        // panel skips the card for this tool; see AgentPanel).
        if (name == "tell_user") {
            if (const auto content = result.value("content", ""); !content.empty())
                controller_.tell_user_message.emit(content);
        }
        if (ms < 0) t.status = "done";
        else if (ms < 1000) t.status = "done (" + std::to_string(ms) + "ms)";
        else {
            char buf[32];
            std::snprintf(buf, sizeof(buf), "done (%.1fs)", ms / 1000.0);
            t.status = std::string(buf);
        }
        if (name == "execute_bash" && result.value("status", "") == "background") {
            const std::string process_id = result.value("process_id", "");
            if (!process_id.empty()) {
                background_calls_.add(process_id, t.id);
                t.done = false;
                t.success = true;
                t.status = "running in background (" + process_id + ")";
                t.result = body;
            }
        }
        // A denied approval ends the turn with no assistant reply (daedalus
        // interrupts the loop) — make the outcome visible on the card
        // instead of a misleading "done".
        if (result.value("status", "") == "denied") {
            t.status = "denied";
            t.success = false;
        }
        controller_.tool_updated.emit(std::move(t));
        controller_.emit_stats(); // §8 — tokens/context grew with this LLM round
        });
    }

    // §REQ-5 (daedalus 2b25f27) — typed overload; no int casting.
    // §7.3/§7.8 — daedalus rebuilt the history during context compression
    // (90% auto loop or host-triggered Agent::compress_context();
    // before/after token counts). Surface it in the chat and refresh the
    // status-bar context figure, which just dropped.
    void on_compaction(std::size_t before_tokens,
                       std::size_t after_tokens) noexcept {
        controller_.compacted.emit(before_tokens, after_tokens);
        controller_.emit_stats();
    }

    void on_error(workbench::ErrorKind kind, std::string_view message,
                  bool will_retry) noexcept {
        // §7.2 — structured error channel. Terminal failures (will_retry
        // == false) are shown in the chat IMMEDIATELY: daedalus feeds a
        // fatal 4xx back into the conversation and loops, ending the turn
        // as Done only after its retry budget is spent — far too late for
        // feedback. Transient errors (will_retry) may still recover; they
        // only feed the detail capture. Everything is mirrored to the
        // error log for after-the-fact diagnosis, tagged with the
        // machine-readable ErrorKind.
        const std::string kind_name = workbench::to_string(kind);
        Logger::instance().error("[" + kind_name + "] " +
                                 (will_retry ? "API error (transient): "
                                             : "API error (terminal): ") +
                                 std::string(message));
        std::string line = "[" + kind_name + "] " + std::string(message);
        if (line.size() > 300) {
            line.resize(300);
            line += "…";
        }
        {
            std::lock_guard lock(errors_mutex_);
            if (recent_errors_.empty() || recent_errors_.back() != line)
                recent_errors_.push_back(line);
            if (recent_errors_.size() > 3) recent_errors_.erase(recent_errors_.begin());
            if (will_retry || line == terminal_error_)
                return; // transient, or the retry loop repeating the same
                        // terminal error — already shown
            terminal_error_ = line;
        }
        // Actionable hints for the failure classes the user can fix (§7.2).
        if (kind == workbench::ErrorKind::Auth)
            line += "\nCheck the API key in Settings → Providers.";
        else if (kind == workbench::ErrorKind::RateLimited)
            line += "\nProvider rate limit — retry shortly or switch model.";
        // New terminal error: surface it live (AgentPanel marshals the
        // signal onto the GTK main loop).
        controller_.error_message.emit(std::move(line));
    }

    void on_log(workbench::LogLevel level, std::string_view message) noexcept {
        // §7.2 — capture Error/Fatal lines so the turn-end error banner can
        // show the real cause (e.g. HTTP 404 body) instead of a generic
        // "agent reported an error". Log lines stay out of the live UI.
        if (level != workbench::LogLevel::Error && level != workbench::LogLevel::Fatal)
            return;
        Logger::instance().error(message); // untruncated mirror (§7.2)
        std::string line(message);
        if (line.size() > 300) {
            line.resize(300);
            line += "…";
        }
        std::lock_guard lock(errors_mutex_);
        // A failing API call is retried in a loop and logs the same line
        // every time — keep consecutive duplicates out of the banner.
        if (!recent_errors_.empty() && recent_errors_.back() == line) return;
        recent_errors_.push_back(std::move(line));
        if (recent_errors_.size() > 3) recent_errors_.erase(recent_errors_.begin());
    }

    void clear_errors() {
        std::lock_guard lock(errors_mutex_);
        recent_errors_.clear();
        terminal_error_.clear();
    }

    // §7.3 — stop-tool summary captured for the turn epilogue ("" when the
    // turn ended without one). Emitted after the final tool event so its
    // chat bubble lands below every tool card.
    std::string take_stop_summary() {
        std::string s = std::move(stop_summary_);
        stop_summary_.clear();
        return s;
    }

    // Newline-joined recent Error/Fatal log lines ("" when none).
    std::string recent_errors_text() const {
        std::lock_guard lock(errors_mutex_);
        std::string out;
        for (const auto& e : recent_errors_) {
            if (!out.empty()) out += '\n';
            out += e;
        }
        return out;
    }

    // Last terminal on_error (will_retry=false) message this turn
    // ("" when none) — the authoritative "turn failed" signal (§7.2).
    std::string terminal_error_text() const {
        std::lock_guard lock(errors_mutex_);
        return terminal_error_;
    }

    bool request_command_approval(std::string_view command) {
        auto gate = std::make_shared<ApprovalGate>();
        {
            std::lock_guard lock(gates_mutex_);
            if (controller_.state() == ChatState::Cancelling) return false;
            gates_.push_back(gate);
        }
        // Ask the UI (main loop) to approve; respond() unblocks us.
        if (controller_.approval_handler_) {
            controller_.approval_handler_(std::string(command),
                                          [gate](bool ok) { gate->respond(ok); });
        } else {
            gate->respond(false); // no handler → deny
        }
        const bool ok = gate->wait();
        std::lock_guard lock(gates_mutex_);
        std::erase(gates_, gate);
        return ok;
    }

    void cancel_all_approvals() {
        std::lock_guard lock(gates_mutex_);
        for (auto& g : gates_) g->cancel();
    }

    // §BUG-008 — a command ran WITHOUT prompting (auto-approve mode or one
    // of daedalus's approval caches). Informational only; mirror it to the
    // error log so there is an audit trail of unprompted executions.
    static void on_command_auto_approved(
        std::string_view command,
        workbench::ApprovalSource source) noexcept {
        const char* why = source == workbench::ApprovalSource::AutoApprove
            ? "auto-approve"
            : source == workbench::ApprovalSource::SessionCache
                ? "session-approved cache"
                : "persisted approvals cache";
        Logger::instance().error("Command ran without approval prompt (" +
                                 std::string(why) + "): " +
                                 std::string(command));
    }

    void on_background_process_completed(
        std::string_view process_id, const json& result) noexcept {
        ui_guard("on_background_process_completed", [&] {
        auto call_id = background_calls_.take_call_id(process_id);
        if (!call_id) return;

        ToolInfo t;
        t.id = std::move(*call_id);
        t.name = "execute_bash";
        t.done = true;
        t.success = tool_result::succeeded(result);
        t.status = result.value("stopped", false) ? "stopped"
                   : t.success ? "done" : "failed";
        t.result = result.dump(2, ' ', false, json::error_handler_t::replace);
        if (t.result.size() > 2000) {
            t.result.resize(2000);
            t.result += " (truncated)";
        }
        controller_.tool_updated.emit(std::move(t));
        });
    }

    void on_turn_requested(std::string_view source) noexcept {
        (void)source;
        // Do not start a jthread from the process monitor. AgentPanel
        // marshals this signal to the GTK main thread first.
        controller_.turn_request_received.emit();
    }

private:
    ChatController& controller_;
    int next_seq_ = 0;
    std::unordered_map<std::string, std::chrono::steady_clock::time_point> started_;
    std::unordered_map<std::string, std::string> live_; // per-call live output tails
    tool_result::BackgroundCallRegistry background_calls_;
    std::mutex gates_mutex_;
    std::vector<std::shared_ptr<ApprovalGate>> gates_;
    mutable std::mutex errors_mutex_;
    std::vector<std::string> recent_errors_;
    std::string terminal_error_;
    std::string stop_summary_; // §7.3 — pending stop-tool summary
};

// ── ChatController ──────────────────────────────────────────────────

ChatController::ChatController(AppServices& services)
    : services_(services), sink_(std::make_shared<PanelSink>(*this)) {}

ChatController::~ChatController() {
    {
        std::lock_guard lock(state_mutex_);
        state_ = ChatState::Cancelling;
    }
    if (auto session = remote_.load()) session->interrupt();
    tool_stop_.request_stop();
    sink_->cancel_all_approvals();
    if (turn_thread_.joinable()) turn_thread_.join();
    remote_.store(nullptr);
}

ChatState ChatController::state() const {
    std::lock_guard lock(state_mutex_);
    return state_;
}

void ChatController::set_state(ChatState s) {
    {
        std::lock_guard lock(state_mutex_);
        state_ = s;
    }
    state_changed.emit(s);
}

void ChatController::set_approval_handler(ApprovalHandler handler) {
    approval_handler_ = std::move(handler);
}

void ChatController::set_context_provider(std::function<std::string()> provider) {
    context_provider_ = std::move(provider);
}

void ChatController::set_thinking_level(workbench::ThinkingLevel level) {
    thinking_level_ = level;
}

bool ChatController::approve_terminal(const std::string& input) {
    if (terminal_auto_approve) {
        PanelSink::on_command_auto_approved(input, workbench::ApprovalSource::AutoApprove);
        return true;
    }
    return sink_->request_command_approval("Terminal input\n" + input);
}

void ChatController::ensure_remote(const std::string& display) {
    const bool codex = engine_ == "codex";
    if (services_.files.workspace().empty()) throw std::runtime_error("Open a workspace before starting chat");
    auto workspace = std::filesystem::canonical(services_.files.workspace()).string();
    json params = {{"cwd", workspace}};
    const auto disabled = services_.store.load_disabled_tools();
    json catalog = json::array();
    for (auto &def : {AppUiTool::get_definition(), WebFetchTool::get_definition(),
                      workbench::brain_definition(),workbench::search_definition(),VaultBroker::definition(),media::definition()}) {
        auto name = def.at("function").at("name").get<std::string>();
        if (std::ranges::find(disabled,name)==disabled.end()) catalog.push_back(def);
    }
    for (auto& action : workbench::desktop_actions()) {
        if (std::ranges::find(disabled, action.name == "web_fetch_many" ? "web_fetch" : "app_ui_control") !=
            disabled.end())
            continue;
        if (std::ranges::find(disabled, action.name) != disabled.end())
            continue;
        catalog.push_back(action.definition());
    }
    if (engine_ == "opencode") {
        if (display != "OpenCode default") params["model"] = display;
    } else if (engine_ == "kimi") {
        params["permissionMode"] = services_.store.get("kimi.permission_mode").value_or("manual");
        if (display != "Kimi Code default") params["model"] = display;
        params["thinking"] = services_.store.get("kimi.effort."+display).value_or("");
    } else if (codex) {
        const auto sandbox = services_.store.get("codex.sandbox");
        params["sandbox"] = sandbox == "danger-full-access" || sandbox == "workspace-write"
                                ? *sandbox : sandbox ? "read-only" : "workspace-write";
        params["approvalPolicy"] = services_.store.get("codex.approval_policy") == "never" ?
                                   "never" : "on-request";
        if (display != "Codex default") params["model"] = display;
    } else {
        auto& db = workbench::SettingsStore::instance();
        auto models = model_bridge::list_models(db, services_.store);
        auto selected = std::find_if(models.begin(), models.end(), [&](const auto& m) {
            return model_bridge::display_name(m) == display;
        });
        if (selected == models.end()) throw std::runtime_error("Unknown Icarus model");
        params["model"] = selected->name;
        params["branch"] = services_.store.get("icarus.thread." + workspace).value_or("");
        params["liveGoals"] = true;
        params["source"] = interactive_source();
        params["autoApprove"] = services_.store.get("agent.auto_approve").value_or("0") == "1";
        params["thinking"] = workbench::to_string(thinking_level_.load());
        params["mcp"] = services_.store.get("agent.mcp_enabled").value_or("1") == "1";
        params["disabledSkills"] = services_.store.load_disabled_skills();
        params["disabledTools"] = services_.store.load_disabled_tools();
        auto id = services_.store.get_model_system_prompt(selected->name);
        if (id > 0) {
            for (const auto& prompt : services_.store.list_system_prompts())
                if (prompt.id == id) params["systemPrompt"] = prompt.prompt;
        } else if (auto type = services_.project_types.detect(workspace)) {
            params["systemPrompt"] = type->system_prompt;
        }
    }
    if (codex && params["sandbox"]=="read-only")
        std::erase_if(catalog.get_ref<json::array_t&>(), [](const json& def) {
            return def.at("function").at("name") == "editor_replace_selection" ||
                   def.at("function").at("name") == "browser_eval";
        });
    params["desktopMcpTools"] = catalog;
    if (remote_.load() && remote_config_ == params) return;
    remote_.store(nullptr);
    remote_config_ = params;
    if (engine_ != "icarus") {
        external_thread_ = services_.store.get(engine_+".thread." + workspace).value_or("");
        if (!external_thread_.empty()) params["threadId"] = external_thread_;
    }
    auto session = std::make_shared<workbench::AppSession>(workbench::AppSession::Callbacks{
        .event = [this,workspace,codex](const std::string& name, const json& p) {
            if (name == "goals/state") {
                const auto& goal = p.at("goal");
                auto status = goal.is_object() ? goal.value("status", "") : "";
                if (goal_active_ && status == "complete") goal_completed_ = true;
                goal_active_ = status == "active";
                if (goal_active_) goal_completed_ = false;
                goals_changed.emit({{"workspace", workspace}, {"engine", engine_}, {"state", p}});
            } else if (name == "thread/compacted" || name == "kimi/compacted") {
                if (!compaction_reported_) {
                    compaction_reported_ = true;
                    sink_->on_compaction(0, 0);
                }
            } else if (name == "thread/tokenUsage/updated" || name == "account/rateLimits/updated" ||
                name == "opencode/usage" || name == "kimi/usage" || name == "kimi/limits") {
                usage_event(name, p);
            } else if (codex && name == "turn/plan/updated" &&
                       p.contains("plan") && p.at("plan").is_array()) {
                ToolInfo card;
                card.id = "plan:" + p.value("turnId","");
                card.name = "Plan";
                card.done = card.success = true; // A snapshot, never a running tool.
                size_t done = 0;
                for (const auto& step : p.at("plan")) {
                    if (!step.is_object()) continue;
                    const auto status = step.value("status","");
                    if (status == "completed") ++done;
                    card.result += status == "completed" ? "✓ " : status == "inProgress" ? "→ " : "○ ";
                    card.result += step.value("step","") + "\n";
                }
                card.status = std::to_string(done) + "/" + std::to_string(p.at("plan").size());
                progress_card.emit(card);
            } else if (name == "item/agentMessage/delta") {
                streamed_ = true;
                sink_->on_assistant_delta(p.value("delta",""));
            } else if (name == "item/started" || name == "item/completed") {
                const auto& item = p.at("item");
                auto type = item.value("type","");
                bool start = name == "item/started";
                if (codex && !start && type == "userMessage")
                    remember_codex_thread();
                if (type == "contextCompaction") {
                    if (!start && !compaction_reported_) {
                        compaction_reported_ = true;
                        sink_->on_compaction(0, 0);
                    }
                } else if (type == "exitedReviewMode") {
                    if (!start) sink_->on_assistant_delta(item.value("review", ""));
                } else if (type == "enteredReviewMode") {
                    return;
                } else if (type == "agentMessage") {
                    if (start) streamed_ = false;
                    else if (!streamed_) sink_->on_assistant_delta(item.value("text",""));
                } else if (codex && type == "plan") {
                    if (!start && !item.value("text","").empty())
                        presentation_message.emit(item.at("text").get<std::string>());
                } else if (codex && type == "subAgentActivity") {
                    ToolInfo card;
                    card.id = "agent:" + p.value("turnId","") + ":" + item.value("agentThreadId","");
                    card.name = "Agent " + item.value("agentPath","");
                    card.status = item.value("kind","");
                    card.done = true;
                    card.success = card.status != "interrupted";
                    card.result = card.name + " · " + card.status;
                    progress_card.emit(card);
                } else if (codex && media::carries_media(item)) {
                    // §ChatMedia 2026-12-21. Never dump a base64 payload to the
                    // tool card. Completion may arrive without a start event.
                    auto id = item.value("id","");
                    auto tool = item.value("tool",type);
                    if (start) sink_->on_tool_call(tool,id,json::object());
                    else {
                        auto preview = media::completed(workspace,item,
                            services_.store.get("chat.show_viewed").value_or("0") == "1");
                        const auto status = item.value("status","completed");
                        const bool failed = status == "failed" || status == "canceled" ||
                            (item.contains("failure") && !item.at("failure").is_null()) ||
                            (item.contains("error") && !item.at("error").is_null());
                        sink_->on_tool_result(tool,id,{{"status",failed ? "error" : status}});
                        if (!preview.empty()) presentation_message.emit(preview);
                    }
                } else if (type != "userMessage" && type != "reasoning") {
                    auto tool = type == "mcpToolCall" ? item.value("tool",type) : item.value("name",type);
                    auto id = item.value("id","");
                    if (start && type == "mcpToolCall")
                        sink_->on_tool_call(tool,id,item.value("arguments",json::object()));
                    else if (start) sink_->on_tool_call(tool,id,item.value("args",item));
                    else sink_->on_tool_result(tool,id,item.value("result",item));
                }
            } else if (name == "icarus/state") {
                verifier_active_changed.emit(p.value("verifier",false));
                if (p.value("compressing",false)) compacting.emit();
            } else if (name == "icarus/catalog") {
                std::lock_guard lock(snapshot_mutex_);
                plugin_ = p.value("plugin","");
                servers_ = p.at("mcp").get<std::vector<std::string>>();
                tools_.clear();
                skills_.clear();
                for (const auto& t : p.at("tools"))
                    tools_.push_back({t.value("name",""),t.value("description",""),{}});
                for (const auto& t : p.at("skills"))
                    skills_.push_back({t.value("name",""),t.value("description",""),{},{}});
            } else if (name == "icarus/stats") {
                workbench::AgentStats st;
                st.iteration = p.at("iteration").get<decltype(st.iteration)>();
                st.max_iterations = p.at("max_iterations").get<decltype(st.max_iterations)>();
                st.prompt_tokens = p.at("prompt_tokens").get<decltype(st.prompt_tokens)>();
                st.completion_tokens = p.at("completion_tokens").get<decltype(st.completion_tokens)>();
                st.total_tokens = p.at("total_tokens").get<decltype(st.total_tokens)>();
                st.cached_tokens = p.at("cached_tokens").get<decltype(st.cached_tokens)>();
                st.max_context_size = p.at("max_context_size").get<decltype(st.max_context_size)>();
                st.message_count = p.at("message_count").get<decltype(st.message_count)>();
                st.completed_tool_calls = p.at("completed_tool_calls").get<decltype(st.completed_tool_calls)>();
                st.failed_tool_calls = p.at("failed_tool_calls").get<decltype(st.failed_tool_calls)>();
                st.active_skill_names = p.at("active_skill_names").get<decltype(st.active_skill_names)>();
                st.loaded_mcp_servers = p.at("loaded_mcp_servers").get<decltype(st.loaded_mcp_servers)>();
                st.cache_status = p.at("cache_status").get<decltype(st.cache_status)>();
                st.cli = "icarus";
                // Older app servers only report prompt/completion and cache hits.
                if (p.contains("response_tokens")) {
                    if (p["response_tokens"].is_number_integer())
                        st.response_tokens = p["response_tokens"].get<int>();
                } else if (st.prompt_tokens > 0 && st.completion_tokens >= 0 &&
                           st.completion_tokens <= INT_MAX - st.prompt_tokens) {
                    st.response_tokens = st.prompt_tokens + st.completion_tokens;
                }
                if (st.total_tokens == 0 && st.response_tokens)
                    st.total_tokens = *st.response_tokens;
                if (p.contains("cache_read")) {
                    if (p["cache_read"].is_number_integer())
                        st.cache_read = p["cache_read"].get<int>();
                } else if (st.cached_tokens > 0 || st.cache_status == workbench::AgentStats::CacheStatus::Reported) {
                    st.cache_read = st.cached_tokens;
                }
                {
                    std::lock_guard lock(snapshot_mutex_);
                    stats_ = std::move(st);
                }
                emit_stats();
            } else if (name == "icarus/background") {
                sink_->on_background_process_completed(p.value("process",""),p.at("result"));
            } else if (name == "icarus/approved") {
                PanelSink::on_command_auto_approved(p.value("command",""),p.at("source").get<workbench::ApprovalSource>());
            } else if (name == "icarus/progress") {
                sink_->on_tool_progress(p.value("name",""), p.value("itemId",""), p.at("progress"));
            } else if (name == "icarus/compacted") {
                sink_->on_compaction(p.value("before",0),p.value("after",0));
            } else if (name == "error" || name == "control/error") {
                if (p.contains("error") && p["error"].is_object())
                    sink_->on_error(workbench::ErrorKind::ApiError,p["error"].value("message","Agent error"),
                                    p.value("willRetry",false));
            }
        },
        .approve = [this, neverAsk = codex && params["approvalPolicy"] == "never"](const std::string& action) {
            if (neverAsk) return false;
            return state() == ChatState::Processing && sink_->request_command_approval(action);
        },
        .pending = [this] {
            remote_pending_ = true;
            turn_request_received.emit();
        },
        .interrupted = [this] { return state() == ChatState::Cancelling; },
        .host_tool = [this, codex, workspace](const std::string& name, const json& args) -> json {
            if (state() == ChatState::Processing && args.is_object()) {
                auto blocked = services_.store.load_disabled_tools();
                if (std::ranges::find(blocked,name)!=blocked.end())
                    return {{"error", "Tool disabled"}};
                const bool read_only = codex && remote_config_.value("sandbox","read-only")=="read-only";
                if (name == "show_media") {
                    auto preview = media::presentation(workspace,args);
                    if (preview.empty())
                        return {{"error", "Expected a supported local workspace media file"}};
                    presentation_message.emit(preview);
                    json receipt = {{"status","ok"},{"presented",true}};
                    if (!codex)
                        receipt["historyMarkdown"] = preview;
                    return receipt;
                }
                if (name == "vault") {
                    const auto action = args.value("action", "");
                    if (read_only && (action == "store" || action == "edit" || action == "delete"))
                        return {{"error", "Read-only access"}};
                    return VaultBroker::run(args, [&](const std::string &question) {
                        return (VaultBroker::auto_approve(engine_, remote_config_) ||
                                sink_->request_command_approval(question)) &&
                               state() == ChatState::Processing;
                    });
                }
                if (name=="web_search")
                    return workbench::run_search(args);
                if (name=="brain") {
                    auto action = args.value("action","");
                    if (read_only && action != "list" && action != "read" && action != "search" &&
                        action != "backlinks" && action != "stats" && action != "tags" &&
                        action != "related" && action != "recent" && action != "duplicates" &&
                        action != "read_many" && action != "links")
                        return {{"error","Read-only access"}};
                    auto request = args;
                    if (args.value("project", "") == "current") {
                        auto* digest =
                            g_compute_checksum_for_string(G_CHECKSUM_SHA256, workspace.c_str(), -1);
                        request["project"] = std::string(digest, 24);
                        g_free(digest);
                    }
                    return workbench::run_brain(request);
                }
                if (name == "web_fetch_many") {
                    if (std::ranges::find(blocked, "web_fetch") != blocked.end())
                        return {{"error", "Fetch disabled"}};
                    auto urls = args.value("urls", json::array());
                    if (!urls.is_array() || urls.empty() || urls.size() > 6)
                        return {{"error", "Supply 1 to 6 URLs"}};
                    json pages = json::array();
                    for (const auto& url : urls) {
                        if (tool_stop_.stop_requested())
                            return {{"error", "Cancelled"}};
                        auto request = args;
                        request["url"] = url;
                        auto page = WebFetchTool::run(request);
                        page["url"] = url;
                        pages.push_back(std::move(page));
                    }
                    return {{"pages", pages}};
                }
                if (name == "web_fetch")
                    return WebFetchTool::run(args);
                auto action = workbench::desktop_action(name);
                if (name == "app_ui_control" || action) {
                    if (std::ranges::find(blocked,"app_ui_control")!=blocked.end())
                        return {{"error","Desktop control disabled"}};
                    const auto cmd = action ? std::string(action->command) : args.value("command","");
                    json values = action ? args : args.value("args",json::object());
                    if (!values.is_object())
                        return {{"error", "Expected an argument object"}};
                    for (const auto &alias : workbench::desktop_actions())
                        if (cmd==alias.command && std::ranges::find(blocked,alias.name)!=blocked.end())
                            return {{"error","Tool disabled"}};
                    auto& settings = workbench::SettingsStore::instance();
                    bool layout = settings.get_bool("desktop.allow_layout", false) && !read_only;
                    auto permitted = [&](std::string_view key) {
                        if ((key == "editor.diff" || key == "editor.diagnostics") &&
                            std::ranges::find(blocked, "editor_read") != blocked.end())
                            return false;
                        if (key == "browser.wait" &&
                            std::ranges::find(blocked, "browser_snapshot") != blocked.end())
                            return false;
                        if (key.starts_with("terminal.") && engine_ != "icarus")
                            return false;
                        if ((key.starts_with("panel.") || key.starts_with("sizer.") ||
                             key == "layout.restore") &&
                            !layout)
                            return false;
                        if (read_only && (key == "editor.replace_selection" || key == "browser.eval" ||
                                          key == "browser.upload" || key == "layout.lock"))
                            return false;
                        for (auto& alias : workbench::desktop_actions())
                            if (alias.command == key &&
                                std::ranges::find(blocked, alias.name) != blocked.end())
                                return false;
                        return key.starts_with("terminal.") || key.starts_with("browser.") ||
                               key.starts_with("layout.") || key.starts_with("panel.") ||
                               key.starts_with("sizer.") ||
                               (key.starts_with("editor.") && key != "editor.documents") ||
                               key == "app.geometry" || key == "app.commands" ||
                               key == "app.capabilities" || key == "workspace.info";
                    };
                    if (!permitted(cmd))
                        return {{"error", "Command unavailable or locked"}, {"code", "permission_denied"}};
                    auto invoke = [&](std::string_view command, const json& options) {
                        return AppUiTool::run({{"command", command}, {"args", options}},
                                              tool_stop_.get_token());
                    };
                    json permissions = {
                        {"read_only", read_only},
                        {"allow_layout", layout},
                        {"sandbox", remote_config_.value("sandbox", "")},
                        {"approval_policy", remote_config_.value("approvalPolicy", "")},
                        {"auto_approve", engine_ == "icarus" ? remote_config_.value("autoApprove", false)
                                         : engine_ == "kimi"
                                             ? remote_config_.value("permissionMode", "") == "yolo"
                                             : remote_config_.value("approvalPolicy", "") == "never"}};
                    if (cmd == "app.commands" || cmd == "app.capabilities") {
                        auto commands = invoke("app.commands", json::object());
                        if (commands.contains("error"))
                            return commands;
                        for (auto it = commands.begin(); it != commands.end();)
                            if (!permitted(it.key()))
                                it = commands.erase(it);
                            else
                                ++it;
                        for (auto& alias : workbench::desktop_actions())
                            if (permitted(alias.command))
                                commands[alias.command] = alias.description;
                        if (!permitted("app.capabilities"))
                            commands.erase("app.capabilities");
                        if (permitted("layout.lock"))
                            commands["layout.lock"] =
                                "Disable agent layout changes. Only the user can re-enable.";
                        if (cmd == "app.commands")
                            return commands;
                        auto tools = json::array();
                        for (const auto& def : remote_config_.at("desktopMcpTools")) {
                            auto tool = def.at("function").value("name", "");
                            if (std::ranges::find(blocked, tool) == blocked.end())
                                tools.push_back(tool);
                        }
                        return {{"tools", tools},       {"version", MONKEYBYTE_VERSION},
                                {"engine", engine_},    {"protocol", "2025-06-18"},
                                {"catalog_version", 2}, {"permissions", permissions},
                                {"commands", commands}};
                    }
                    if (cmd == "layout.lock") {
                        settings.set_bool("desktop.allow_layout", false);
                        return {{"locked", true}};
                    }
                    if (cmd == "workspace.info") {
                        json out = {{"cwd", workspace}};
                        auto include = values.value("include", std::vector<std::string>{});
                        auto wants = [&](std::string_view field) {
                            return std::ranges::find(include, "all") != include.end() ||
                                   std::ranges::find(include, field) != include.end();
                        };
                        if (wants("project")) {
                            auto root = std::filesystem::path(workspace);
                            out["name"] = root.filename().string();
                            if (auto type = services_.project_types.detect(workspace))
                                out["project_type"] = type->id;
                            out["has_agents_md"] = std::filesystem::exists(root / "AGENTS.md");
                            out["has_plan_md"] = std::filesystem::exists(root / "plan.md");
                            for (auto [file, system] : {std::pair{"CMakeLists.txt", "cmake"},
                                                        {"Makefile", "make"},
                                                        {"Cargo.toml", "cargo"},
                                                        {"package.json", "npm"}})
                                if (std::filesystem::exists(root / file)) {
                                    out["build_system"] = system;
                                    break;
                                }
                            out["monkeybyte_version"] = MONKEYBYTE_VERSION;
                            out["engine"] = engine_;
                        }
                        if (wants("git"))
                            out["git"] = desktop::git_status(workspace);
                        if (wants("permissions"))
                            out["permissions"] = permissions;
                        if (wants("editor") && permitted("editor.list") && permitted("editor.info"))
                            out["editor"] =
                                invoke("editor.documents", {{"root", workspace}, {"list", true}});
                        return out;
                    }
                    if (cmd == "editor.info" || cmd == "editor.list" || cmd == "editor.read" ||
                        cmd == "editor.diff" || cmd == "editor.diagnostics") {
                        bool full = cmd == "editor.diff" || cmd == "editor.diagnostics";
                        if (full && !permitted("editor.read"))
                            return {{"error", "Buffer access disabled"}};
                        auto doc =
                            invoke("editor.documents",
                                   {{"root", workspace},
                                    {"list", cmd == "editor.list"},
                                    {"read", full || cmd == "editor.read"},
                                    {"path", values.value("path", "")},
                                    {"offset", full ? 0 : values.value("offset", 0)},
                                    {"max_bytes", full ? 1000000 : values.value("max_bytes", 64000)}});
                        if (!full || doc.contains("error"))
                            return doc;
                        if (doc.value("truncated", false))
                            return {{"error", "Buffer exceeds 1 MB"}};
                        if (cmd == "editor.diagnostics")
                            return desktop::diagnostics(doc);
                        return desktop::compare(workspace, doc, values.value("base", "disk") == "git");
                    }
                    if (cmd == "browser.close" && values.contains("tab"))
                        values["url"] = values.at("tab");
                    if (cmd == "browser.wait") {
                        if (!permitted("browser.snapshot"))
                            return {{"error", "Snapshot disabled"}};
                        values["probe"] = true;
                        auto until = std::chrono::steady_clock::now() +
                                     std::chrono::milliseconds(
                                         std::clamp(values.value("timeout_ms", 5000), 1, 30000));
                        do {
                            auto result = invoke("browser.snapshot", values);
                            if (result.contains("error") || result.value("ready", false))
                                return result;
                            std::this_thread::sleep_for(std::chrono::milliseconds(100));
                        } while (std::chrono::steady_clock::now() < until && !tool_stop_.stop_requested());
                        return {{"error", "Wait expired"}, {"code", "timeout"}};
                    }
                    if (cmd.starts_with("layout."))
                        return invoke(cmd, values);
                    if (cmd=="editor.open" || cmd=="editor.open_as" || cmd=="browser.upload") {
                        namespace fs=std::filesystem;
                        std::error_code ec;
                        auto path = fs::canonical(fs::path(workspace)/values.value("path",""),ec);
                        auto relative = path.lexically_relative(workspace);
                        if (ec || relative.empty() || *relative.begin()==".." || !fs::is_regular_file(path,ec))
                            return {{"error","Choose an existing file in this workspace"}};
                        values["path"]=path.string();
                    }
                    if (cmd=="browser.open" || cmd=="browser.navigate") {
                        auto url = values.value("url","");
                        if (!url.starts_with("http://") && !url.starts_with("https://"))
                            return {{"error","Expected an HTTP or HTTPS URL"}};
                    }
                    if (engine_!="icarus" && cmd.starts_with("terminal."))
                        return {{"error","Use the CLI's own terminal permissions"}};
                    if (read_only && (cmd=="editor.replace_selection" || cmd=="browser.eval" || cmd=="browser.upload"))
                        return {{"error","Read-only access"}};
                    if (cmd.starts_with("editor.") || cmd.starts_with("browser.") || cmd.starts_with("panel.") ||
                        cmd.starts_with("sizer.") || cmd.starts_with("terminal.") || cmd=="app.geometry" ||
                        cmd=="app.commands") {
                        struct Reset {
                            ~Reset() { terminal_auto_approve = false; }
                        } reset;
                        terminal_auto_approve = cmd == "terminal.send" &&
                            remote_config_.value("autoApprove",false) &&
                            services_.store.get("agent.auto_approve").value_or("0") == "1";
                        return AppUiTool::run({{"command",cmd},{"args",values}},tool_stop_.get_token());
                    }
                }
            }
            return {{"status","error"},{"error","Host operation unavailable"}};
        }});
    if (engine_!="icarus") {
        std::lock_guard lock(snapshot_mutex_);
        servers_ = {"monkeybyte"};
        tools_.clear();
        for (const auto &def : catalog) {
            auto &f=def.at("function");
            tools_.push_back({f.at("name"),f.at("description"),{}});
        }
    }
    remote_.store(session);
    auto opened = session->open_cli(engine_, params, codex);
    if (!opened) throw std::runtime_error(opened.error());
    if (engine_ != "icarus") {
        const auto id = opened->at("thread").at("id").get<std::string>();
        if (codex && !external_thread_.empty() && external_thread_ != id)
            agent_summary.emit("Codex couldn’t find the saved conversation. Started a new one.");
        external_thread_ = id;
        if (!codex)
            services_.store.set(engine_ + ".thread." + workspace, id);
    }
    active_model_display_ = display;
    active_workspace_ = workspace;
}

// §Codex (2026-12-22) Opening a session for /skills alone creates no saved history.
void ChatController::remember_codex_thread() {
    if (external_thread_.empty() || active_workspace_.empty()) return;
    const auto key = "codex.thread." + active_workspace_;
    if (services_.store.get(key) != external_thread_)
        services_.store.set(key, external_thread_);
}

std::string ChatController::remote_turn(const std::string& text, std::string_view command) {
    const bool compress = command == "/compact";
    const bool review = command == "/review";
    streamed_ = false;
    compaction_reported_ = false;
    const auto effort = engine_ == "codex" ?
        services_.store.get("codex.effort." + active_model_display_).value_or("") : "";
    auto session = remote_.load();
    if (command == "/goal" || command == "/goals") {
        auto result = session->goal(text);
        // A follow-up submitted during the final step reaches the owner
        // just after the engine checked its empty queue. Start it once.
        if (result && goal_completed_ && text.starts_with("/goal next ") &&
            result->at("goal").is_object() && result->at("goal").value("status","") == "complete" &&
            result->at("queue").size() == 1 && state() == ChatState::Processing)
            result = session->goal("/goal start");
        goal_completed_ = false;
        if (!result) {
            error_message.emit(result.error());
            return "done";
        }
        goals_changed.emit({{"workspace", active_workspace_}, {"engine", engine_}, {"state", *result}});
        goal_active_ = result->at("goal").is_object() && result->at("goal").value("status","") == "active";
        goal_pending_ = result->value("goalPending", goal_pending_);
        if (text != "/goals")
            agent_summary.emit(workbench::Goals::describe(*result));
        return "done";
    }
    if (command == "/skills") {
        std::string report = "Available skills";
        if (engine_ == "icarus") {
            for (const auto& skill : skills()) report += "\n• " + skill.name + " — " + skill.description;
        } else {
            auto result = session->list_skills();
            if (!result) throw std::runtime_error(result.error());
            for (const auto& skill : result->at("skills"))
                report += "\n• " + skill.at("name").get<std::string>() + " — " + skill.value("description", "");
        }
        agent_summary.emit(report == "Available skills" ? "No skills available." : report);
        return "done";
    }
    if (command == "/fork") {
        auto result = session->fork_thread();
        if (!result) throw std::runtime_error(result.error());
        auto branch = result->at("branch").get<std::string>();
        services_.store.set(engine_ + ".thread." + active_workspace_, branch);
        goals_changed.emit({{"workspace", active_workspace_}, {"engine", engine_}, {"state", nullptr}});
        goal_pending_ = goal_completed_ = goal_active_ = false;
        remote_.store(nullptr); // Reopen with normal workspace and permission checks.
        agent_summary.emit("Continuing on fork " + branch);
        return "done";
    }
    auto result = session->turn(review && engine_ == "icarus" ? workbench::review_prompt : text,
                                compress, effort, [this, &session, compress] {
        if (compress) return;
        // AppSession is accepting controls now, even before the CLI supplies
        // a turn id. Serialize the handoff with clicks arriving during startup.
        std::lock_guard lock(state_mutex_);
        if (state_ == ChatState::Processing) {
            for (auto& guidance : startup_steers_) session->steer(std::move(guidance));
        }
        startup_steers_.clear();
    }, review && engine_ == "codex");
    if (!result) throw std::runtime_error(result.error());
    if (engine_ == "codex" && !compress && result->value("status", "") == "completed" &&
        !result->value("id", "").empty())
        remember_codex_thread();
    goal_pending_ = result->value("goalPending", false);
    auto status = result->value("status","");
    if (status == "completed") return "done";
    if (status == "interrupted") return "cancelled";
    if (sink_->terminal_error_text().empty()) {
        auto& error = (*result)["error"];
        sink_->on_error(workbench::ErrorKind::ApiError,
            error.is_object() ? error.value("message","Turn failed") : "Turn failed",false);
    }
    return "error";
}

void ChatController::run_pending_turn() {
    if (remote_pending_.exchange(false) && remote_.load()) {
        {
            std::lock_guard lock(state_mutex_);
            if (state_ == ChatState::Processing) { turn_requested_ = true; return; }
            if (state_ == ChatState::Cancelling || active_model_display_.empty()) return;
        }
        send_message("",active_model_display_);
        return;
    }
}

bool ChatController::steer_message(const std::string& text) {
    if (text.empty() || !workbench::chat_command(text).empty()) return false;

    // Match normal Send's agent-only editor context, but keep the immediate
    // chat echo limited to what the user actually typed.
    std::string full = text;
    if (context_provider_) {
        std::string ctx;
        ui_guard("context_provider", [&] { ctx = context_provider_(); });
        if (!ctx.empty()) full = ctx + "\n\n" + text;
    }

    {
        std::lock_guard lock(state_mutex_);
        if (state_ != ChatState::Processing) return false;
        auto session = remote_.load();
        if (!startup_steers_.empty() || !session || !session->steer(full))
            startup_steers_.push_back(std::move(full));
    }
    user_message_sent.emit(text);
    // §CHIMPFLOW (2026-12-21): a dictated steer continues the same CLI
    // turn. Resume after its echo closes the interrupted bubble.
    narration_started.emit(++narration_serial_);
    return true;
}

void ChatController::send_message(const std::string& text,
                                  const std::string& model_display) {
    const auto command = workbench::chat_command(text);
    if (command == "/review" && engine_ == "kimi") {
        error_message.emit("Review is unavailable in Kimi Code.");
        finished.emit("error");
        return;
    }
    if (text.empty() && !remote_.load()) return;
    if (model_display.empty()) {
        error_message.emit("No model selected. Add one in Settings → Models.");
        set_state(ChatState::Idle);
        return;
    }

    // Attach contextual info (e.g. editor selection) for the agent only;
    // the chat bubble still shows just what the user typed. Evaluated on
    // the GTK main thread, before anything is queued.
    std::string full = text;
    if (engine_ == "icarus" && (text == "/goals" || text == "/goal status") &&
        state() == ChatState::Processing) {
        if (auto session = remote_.load())
            session->refresh_goals();
        return;
    }
    if (command.empty() && !text.empty() && context_provider_) {
        std::string ctx;
        ui_guard("context_provider", [&] { ctx = context_provider_(); });
        if (!ctx.empty()) full = ctx + "\n\n" + text;
    }

    // Every NORMAL message lands in the host queue first. When a turn is
    // already running it stays queued until the turn thread's drain loop
    // picks it up. Keeping normal submission on the driving thread preserves
    // editor context and echo ordering; steers use their own thread-safe API.
    // The push and
    // the state check/transition share state_mutex_ with the drain loop's
    // final empty-check, so a message can never strand between "queue
    // empty" and "gone Idle".
    bool mid_turn = false;
    {
        std::lock_guard lock(state_mutex_);
        mid_turn = state_ == ChatState::Processing ||
                   state_ == ChatState::Cancelling;
        if (text.empty()) turn_requested_ = true;
        else
            queued_messages_.push_back({(command.empty() || command == "/goal" || command == "/goals")
                                            ? std::move(full)
                                            : std::string{},
                                        command});
        if (!mid_turn) state_ = ChatState::Processing;
    }
    if (!text.empty() && (command.empty() || command == "/review")) user_message_sent.emit(text); // immediate user echo
    if (mid_turn) return;
    narration_started.emit(++narration_serial_);
    state_changed.emit(ChatState::Processing);

    if (turn_thread_.joinable()) turn_thread_.join();
    tool_stop_ = std::stop_source{};
    try {
    turn_thread_ = std::jthread(
        [this, model_display](std::stop_token) {
        std::string reason = "done";
        bool transitioned = false; // loop sets the resting state atomically
        try {
            // Per-turn capture — errors from a previous turn must not
            // leak into this turn's banner.
            sink_->clear_errors();
            goal_completed_ = false;
            bool first_turn = true;
            for (;;) {
                std::string next;
                std::string_view action;
                {
                    std::lock_guard lock(state_mutex_);
                    if (state_ == ChatState::Cancelling || reason != "done") {
                        queued_messages_.clear();
                        startup_steers_.clear();
                        turn_requested_ = false;
                        if (state_ == ChatState::Cancelling) reason = "cancelled";
                        goal_pending_ = false;
                    } else if (goal_pending_ && engine_ != "icarus" &&
                               (queued_messages_.empty() ||
                                !queued_messages_.front().text.starts_with("/goal next "))) {
                        // These turns have already started in the CLI.
                        goal_pending_ = false;
                    } else if (!queued_messages_.empty()) {
                        // §Commands 2026-12-17. Merge adjacent prompts only.
                        // A command separates the prompts before and after it.
                        action = queued_messages_.front().command;
                        do {
                            if (!next.empty()) next += "\n\n";
                            next += queued_messages_.front().text;
                            queued_messages_.pop_front();
                        } while (action.empty() && !queued_messages_.empty() &&
                                 queued_messages_.front().command.empty());
                    } else if (turn_requested_) {
                        turn_requested_ = false;
                    } else if (!startup_steers_.empty()) {
                        // Click between the CLI finishing and the drain check.
                        next = std::move(startup_steers_.front());
                        startup_steers_.pop_front();
                    } else if (goal_pending_) {
                        goal_pending_ = false;
                    } else {
                        state_ = ChatState::Idle;
                        transitioned = true;
                    }
                }
                if (transitioned || reason != "done") break;
                // A queued Send starts a new reply without a new Processing
                // transition. A steer stays part of the original reply.
                if (!first_turn) narration_started.emit(++narration_serial_);
                first_turn = false;
                ensure_remote(model_display);
                if (action == "/compact") compacting.emit();
                reason = remote_turn(next, action);
            }
        } catch (const std::exception& e) {
            remote_.store(nullptr);
            goal_pending_ = false;
            reason = state() == ChatState::Cancelling ? "cancelled" : "error";
            {
                std::lock_guard lock(state_mutex_);
                queued_messages_.clear();
                startup_steers_.clear();
                turn_requested_ = false;
            }
            Logger::instance().error(std::string("Turn failed with exception: ") + e.what());
            if (reason == "error") sink_->on_error(workbench::ErrorKind::Internal,e.what(),false);
        }
        // §7.3 — the stop-tool summary closes the turn: emit it after every
        // tool/text event so its bubble appends below all tool cards.
        if (auto summary = sink_->take_stop_summary(); !summary.empty())
            agent_summary.emit(std::move(summary));
        emit_stats(); // §8 — final numbers before the turn closes
        const ChatState rest = reason == "error" ? ChatState::Error
                                                 : ChatState::Idle;
        if (!transitioned) {
            // Exception path: the loop's atomic transition never ran.
            std::lock_guard lock(state_mutex_);
            state_ = rest;
        }
        state_changed.emit(rest);
        finished.emit(reason);
    });
    } catch (const std::system_error& e) { // jthread spawn failed
        Logger::instance().error(std::string("send_message: ") + e.what());
        error_message.emit(e.what());
        set_state(ChatState::Error);
        finished.emit("error");
    }
}

// §Usage 2026-12-15. Quotas describe the account, not context occupancy.
// Keep a new token sample independent of the last valid quota snapshot.
void ChatController::usage_event(std::string_view event, const json& data) {
    if (!data.is_object()) return;
    const bool kimi = event.starts_with("kimi/");
    const std::string driver = event == "opencode/usage" ? "opencode" : kimi ? "kimi" : "codex";
    if (engine_ != driver) return;
    auto count = [](const json& object, const char* key) -> std::optional<int> {
        auto it = object.find(key);
        if (it == object.end() || !it->is_number_integer()) return {};
        auto value = it->get<std::int64_t>();
        if (value < 0 || value > INT_MAX) return {};
        return static_cast<int>(value);
    };
    try {
        std::lock_guard lock(snapshot_mutex_);
        workbench::AgentStats next;
        if (stats_ && stats_->cli == driver) next = *stats_;
        next.cli = driver;
        if (event == "thread/tokenUsage/updated") {
            const auto& last = data.at("tokenUsage").at("last");
            next.response_tokens = count(last, "totalTokens");
            next.cache_read = count(last, "cachedInputTokens");
        } else if (event == "opencode/usage") {
            const auto& cache = data.at("cache");
            next.cache_read = count(cache, "read");
            auto total = std::int64_t(count(data, "input").value_or(0)) + count(data, "output").value_or(0)
                       + next.cache_read.value_or(0) + count(cache, "write").value_or(0);
            if (total <= INT_MAX) next.response_tokens = static_cast<int>(total);
        } else if (event == "kimi/usage") {
            auto input = count(data, "input_other");
            auto output = count(data, "output");
            next.cache_read = count(data, "input_cache_read");
            if (!input || !output) return;
            std::int64_t total = std::int64_t(*input) + *output + next.cache_read.value_or(0)
                               + count(data, "input_cache_creation").value_or(0);
            if (total > INT_MAX) return;
            next.response_tokens = static_cast<int>(total);
        } else {
            std::vector<workbench::AgentStats::Allowance> limits;
            const auto& windows = kimi ? data : data.at("rateLimits");
            if (!windows.is_object()) return;
            if (!kimi && windows.contains("limitId") && windows["limitId"].is_string() &&
                windows["limitId"] != "codex") return;
            for (auto key : {"primary", "secondary", "limit5h", "limit7d", "monthCode", "monthTotal"}) {
                auto it = windows.find(key);
                if (it == windows.end() || !it->is_object()) continue;
                const auto& window = *it;
                auto used = window.find(kimi ? "usedRatio" : "usedPercent");
                if (used == window.end() || !used->is_number()) continue;
                double percent = used->get<double>() * (kimi ? 100.0 : 1.0);
                if (percent < 0 || percent > 100) continue;
                std::string label;
                std::int64_t reset = 0;
                if (kimi) {
                    const std::string_view kind = key;
                    if (kind == "limit5h") label = "5h";
                    else if (kind == "limit7d") label = "Weekly";
                    else if (kind == "monthCode") label = "Code/mo";
                    else if (kind == "monthTotal") label = "Monthly";
                    else continue;
                    if (window.contains("resetAt") && window["resetAt"].is_string()) {
                        auto stamp = window.at("resetAt").get<std::string>();
                        if (auto* date = g_date_time_new_from_iso8601(stamp.c_str(), nullptr)) {
                            reset = g_date_time_to_unix(date);
                            g_date_time_unref(date);
                        }
                    }
                } else {
                    auto mins = count(window, "windowDurationMins");
                    if (!mins || !*mins) continue;
                    if (*mins == 10080) label = "Weekly";
                    else if (*mins % 1440 == 0) label = std::to_string(*mins / 1440) + "d";
                    else if (*mins % 60 == 0) label = std::to_string(*mins / 60) + "h";
                    else label = std::to_string(*mins) + "m";
                    if (window.contains("resetsAt") && window["resetsAt"].is_number_integer())
                        reset = window["resetsAt"].get<std::int64_t>();
                }
                limits.push_back({label, 100.0 - percent, reset});
            }
            if (limits.empty() && !windows.empty()) return;
            next.allowances = std::move(limits);
        }
        stats_ = std::move(next);
    } catch (const json::exception&) {
        return; // Optional CLI telemetry may be missing or version-dependent.
    }
    emit_stats();
}

std::optional<workbench::AgentStats> ChatController::stats() const {
    std::lock_guard lock(snapshot_mutex_);
    return stats_;
}

// §MSG-HEADERS — GLib's get_user_name() (getpwuid), NOT the $USER env:
// a sudo/su shell can leave $USER pointing at the previous account.
std::string ChatController::interactive_source() {
    return "user:" + Glib::get_user_name();
}

// §8 — status-bar stats. Called from sink callbacks (agent thread) and the
// turn epilogue; a missing agent means there is nothing to publish.
void ChatController::emit_stats() {
    if (auto snapshot = stats()) stats_changed.emit(*snapshot);
}

std::string ChatController::active_plugin() const {
    std::lock_guard lock(snapshot_mutex_);
    return engine_ == "icarus" ? plugin_ : engine_;
}

std::string ChatController::last_terminal_error() const {
    return sink_->terminal_error_text();
}

std::vector<workbench::ToolInfo> ChatController::tools() const {
    std::lock_guard lock(snapshot_mutex_);
    return tools_;
}

std::vector<workbench::SkillInfo> ChatController::skills() const {
    std::lock_guard lock(snapshot_mutex_);
    return skills_;
}

std::vector<std::string> ChatController::mcp_servers() const {
    std::lock_guard lock(snapshot_mutex_);
    return servers_;
}

void ChatController::cancel() {
    // §STOP-BTN-FIX (2026-10-22, "Stop works once then dead" report):
    // accept Cancelling too, not just Processing. The first press sets
    // Cancelling and — while a queued follow-up turn keeps the drain
    // loop running — nothing ever moves the state back to Processing, so
    // the old `!= Processing` guard turned every later press into a no-op.
    // Each press re-fires the cancel: N clicks on Stop cancel N times.
    const auto s = state();
    if (s != ChatState::Processing && s != ChatState::Cancelling) return;
    set_state(ChatState::Cancelling);
    if (auto session = remote_.load()) session->interrupt();
    tool_stop_.request_stop();
    sink_->cancel_all_approvals();
    // the turn thread emits finished("cancelled") and resets to Idle
}

void ChatController::restore_history(AgentHistoryLoader::Callback callback) {
    const auto& workspace = services_.files.workspace();
    if (engine_ != "icarus") {
        auto key = engine_ + ".thread." + std::filesystem::weakly_canonical(workspace).string();
        auto id = services_.store.get(key).value_or("");
        if (id.empty()) { callback({},{}); return; }
        history_loader_.restore(workspace,std::move(callback),id,engine_,
            services_.store.get("chat.show_viewed").value_or("0") == "1");
        return;
    }
    auto key = "icarus.thread." + std::filesystem::weakly_canonical(workspace).string();
    history_loader_.restore(workspace, std::move(callback), services_.store.get(key).value_or(""), engine_);
}

void ChatController::clear(bool wipe_session) {
    history_loader_.cancel();
    set_state(ChatState::Cancelling);
    if (auto session = remote_.load()) session->interrupt();
    tool_stop_.request_stop();
    sink_->cancel_all_approvals();
    if (turn_thread_.joinable()) turn_thread_.join();
    remote_.store(nullptr);
    goal_pending_ = goal_completed_ = goal_active_ = false;
    remote_pending_ = false;
    external_thread_.clear();
    // Resolve the target root before active_workspace_ is reset below.
    const std::filesystem::path wipe_root =
        !active_workspace_.empty() ? std::filesystem::path(active_workspace_)
        : services_.files.workspace().empty() ? std::filesystem::path(".")
                                              : services_.files.workspace();
    {
        std::lock_guard lock(snapshot_mutex_);
        // Clearing a conversation does not reset the subscription. Switching
        // engines or workspaces uses clear(false) and drops the entire sample.
        if (wipe_session && stats_ && !stats_->allowances.empty()) {
            stats_->response_tokens.reset();
            stats_->cache_read.reset();
        } else {
            stats_.reset();
        }
        tools_.clear();
        skills_.clear();
        servers_.clear();
        plugin_.clear();
    }
    turn_requested_ = false;
    // After teardown, so no daedalus flush worker can re-save the chain.
    if (wipe_session && services_.files.workspace().empty() && active_workspace_.empty()) wipe_session = false;
    if (wipe_session && engine_ != "icarus")
        services_.store.set(engine_+".thread." + std::filesystem::weakly_canonical(wipe_root).string(),"");
    else if (wipe_session) wipe_agent_session(wipe_root);
    active_model_display_.clear();
    active_workspace_.clear();
    {
        // Drop queued-but-unsent user messages as well (turn thread
        // already joined above, so no concurrent pop).
        std::lock_guard lock(state_mutex_);
        queued_messages_.clear();
        startup_steers_.clear();
    }
    set_state(ChatState::Idle);
    stats_changed.emit(stats().value_or(workbench::AgentStats{}));
}

void ChatController::wipe_agent_session(const std::filesystem::path& root) {
    if (root.empty()) return;
    auto key = "icarus.thread." + std::filesystem::weakly_canonical(root).string();
    auto result = workbench::AppSession::icarus_request("icarus/clear",
        {{"cwd",root.string()}, {"branch", services_.store.get(key).value_or("")}});
    if (!result) error_message.emit(result.error());
}

} // namespace monkeybyte
