#pragma once

#include "monkeybyte/backend/AgentHistoryLoader.h"
#include "monkeybyte/ui/chat/ConversationModel.h"

#include <workbench/types/ApprovalSource.h>
#include <workbench/types/LogLevel.h>
#include <workbench/AppSession.h>
#include <workbench/types/AgentStats.h>
#include <workbench/types/HistoryEntry.h>
#include <workbench/types/SkillInfo.h>
#include <workbench/types/ThinkingLevel.h>
#include <workbench/types/ToolInfo.h>

#include <atomic>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <sigc++/sigc++.h>
#include <stop_token>
#include <string>
#include <thread>
#include <vector>

namespace monkeybyte {

struct AppServices;
class PanelSink;

// §7.6 — agent lifecycle state machine.
enum class ChatState { Idle, Processing, Cancelling, Error };

// Routes the panel to one owned Icarus or Codex app-server process.
// The agent runs turns on a worker thread; sink callbacks arrive on the
// agent/HTTP threads, so UI receivers MUST marshal to the GTK main loop
// (AgentPanel does this via Glib::signal_idle().connect_once).
class ChatController {
public:
    explicit ChatController(AppServices& services);
    ~ChatController();

    ChatController(const ChatController&) = delete;
    ChatController& operator=(const ChatController&) = delete;

    void set_engine(std::string engine) { engine_ = std::move(engine); }
    void send_message(const std::string& text, const std::string& model_display);
    // Inject guidance into the active turn after its current complete
    // tool-call batch. Returns false when no agent turn is actively running.
    bool steer_message(const std::string& text);
    // GTK-main-thread entry point for AgentSink::on_turn_requested. The
    // library has already queued the completion; this only schedules a drain.
    void run_pending_turn();
    void cancel();
    // Agent teardown. wipe_session=true (user /clear, 🗑 button, workspace
    // change) also removes daedalus's persisted message chain so the next
    // agent build doesn't silently restore the cleared conversation;
    // wipe_session=false (settings rebuild, chat kept) preserves it.
    void clear(bool wipe_session);

    // Worker-thread, read-only persisted-history restoration. The callback
    // runs on the history worker; AgentPanel marshals it to GTK. No live Agent
    // is built and no agent subsystem is initialized on the UI thread.
    void restore_history(AgentHistoryLoader::Callback callback);

    ChatState state() const;

    // §7.8 — user commands. Idle-only, main-thread accessors; return
    // empty/nullopt when no agent session exists yet.
    bool has_agent() const { return remote_.load() != nullptr; }
    std::optional<workbench::AgentStats> stats() const;
    void usage_event(std::string_view event, const nlohmann::json& payload);
    // §7.2 — last terminal on_error text of the current/last turn (""
    // when none): the same string the error banner shows. Exposed for the
    // UiControl chat.send hook so a headless caller gets the real cause.
    // Backed by the sink's mutex-guarded capture, NOT agent_->last_error()
    // — the hook calls this from the GTK main thread, where daedalus's
    // driving-thread-only accessors are off-limits (and the turn may even
    // still be running, on the timeout path).
    std::string last_terminal_error() const;
    std::vector<workbench::ToolInfo> tools() const;
    std::vector<workbench::SkillInfo> skills() const;
    std::vector<std::string> mcp_servers() const;
    // §ProviderPlugins — name of the provider plugin the running session
    // resolved to ("" when no agent exists yet).
    std::string active_plugin() const;

    // §ThinkingLevel — host-selected thinking level (chat header dropdown).
    // Passed to Icarus on the next session configuration. Updated on
    // every build so a fresh session keeps the selection.
    void set_thinking_level(workbench::ThinkingLevel level);

    // §MSG-HEADERS (2026-10-04) — origin stamped on every interactive
    // user message ("user:<login>"). Exposed so the panel can label the
    // echo bubble with the SAME source the agent will stamp into the
    // message's `_meta`: a live bubble and its restored copy read
    // identically. Static: derived from the environment only.
    static std::string interactive_source();

    // §7.8 /compress — ask daedalus to compress the live session's history
    // (Agent::compress_context, daedalus §AutoCompress; no user message is
    // sent). Mid-turn it's a flag consumed at the end of the current cycle
    // (honored even on cancel); idle it compresses IMMEDIATELY and
    // synchronously on the caller's thread, so the idle case runs on the
    // turn thread here. Feedback: the before/after bubble arrives via
    // compacted (on_compaction) on success; every other outcome is known
    // from the CompressResult return (§COMPRESS-RESULT, daedalus 2b25f27)
    // and reported via error_message. Returns false only when there is no
    // session, so the caller skips its own "requested" bubble.
    bool compress_context();

    // The UI registers a handler that asks the user to approve a bash
    // command (daedalus auto_approve=false). Called on the GTK main loop;
    // must invoke `respond(approved)` exactly once.
    using ApprovalHandler =
        std::function<void(const std::string& command, std::function<void(bool)> respond)>;
    bool approve_terminal(const std::string& input);
    void set_approval_handler(ApprovalHandler handler);

    // Optional hook returning extra context (e.g. the current editor
    // selection) that is prepended to the submitted message. Evaluated on
    // the GTK main thread inside send_message, before the turn thread runs.
    void set_context_provider(std::function<std::string()> provider);

    // signals (worker thread!)
    sigc::signal<void(ChatState)> state_changed;
    // Worker thread: precise supervisor role changes, for disabling Steer
    // and showing generic validation activity without exposing its output.
    sigc::signal<void(bool)> verifier_active_changed;
    sigc::signal<void(std::string)> user_message_sent; // echo for the UI
    sigc::signal<void(std::string)> text_delta;        // assistant text chunk
    sigc::signal<void(std::string)> agent_summary;     // stop-tool summary (§7.3)
    sigc::signal<void(std::string)> tell_user_message; // tell_user content → bubble (§7.3)
    sigc::signal<void(ToolInfo)> tool_started;
    sigc::signal<void(ToolInfo)> tool_updated;         // progress / done
    sigc::signal<void(std::string)> error_message;
    sigc::signal<void(std::string)> finished;          // done reason
    // Worker thread: a library-originated pending message needs a turn.
    // AgentPanel marshals this to run_pending_turn() on the GTK main loop.
    sigc::signal<void()> turn_request_received;
    // §7.6/§7.3/§7.8 — context compression (daedalus does it — the 90%
    // auto-compress loop or a host-triggered Agent::compress(), §7.8):
    // compacting fires when it starts (AgentState::Compressing), compacted
    // when history was rebuilt (AgentSink::on_compaction, before/after
    // token counts).
    sigc::signal<void()> compacting;
    sigc::signal<void(std::size_t, std::size_t)> compacted;
    // §8 — live agent stats for the status bar: emitted from sink callbacks
    // (tool results, state changes) and at turn end; zeroed on clear().
    sigc::signal<void(workbench::AgentStats)> stats_changed;

private:
    friend class PanelSink;

    void set_state(ChatState s);
    void emit_stats(); // agent thread: publish current AgentStats
    // Remove daedalus's persisted session for `root` (messages.json +
    // .tmp/.crash mirrors + SQLite mirror row) via daedalus's public
    // resolve_agent_dir / SettingsStore::delete_messages_json.
    void wipe_agent_session(const std::filesystem::path& root);

    AppServices& services_;
    std::shared_ptr<PanelSink> sink_;
    mutable std::mutex snapshot_mutex_;
    std::optional<workbench::AgentStats> stats_;
    std::vector<workbench::ToolInfo> tools_;
    std::vector<workbench::SkillInfo> skills_;
    std::vector<std::string> servers_;
    std::string plugin_;
    bool compress_pending_ = false;
    std::string engine_ = "icarus";
    std::atomic<std::shared_ptr<workbench::AppSession>> remote_;
    std::atomic<bool> remote_pending_{false};
    nlohmann::json remote_config_;
    bool streamed_ = false;
    std::string external_thread_;
    void ensure_remote(const std::string& display);
    std::string remote_turn(const std::string& text, bool compress);
    AgentHistoryLoader history_loader_;
    std::stop_source tool_stop_;
    std::jthread turn_thread_;

    std::string active_model_display_;
    std::string active_workspace_;
    std::atomic<workbench::ThinkingLevel> thinking_level_{workbench::ThinkingLevel::Default};

    ApprovalHandler approval_handler_;
    std::function<std::string()> context_provider_;

    mutable std::mutex state_mutex_;
    ChatState state_ = ChatState::Idle;
    // Busy sends are joined in FIFO order by the driver under state_mutex_.
    std::deque<std::string> queued_messages_;
    std::deque<std::string> startup_steers_;
    // Set by a background-completion wake while the worker is busy. If the
    // turn thread has returned, the wake starts a fresh drain via send_message("").
    // Icarus owns pending messages. The host only forwards a drain request.
    bool turn_requested_ = false;
};

} // namespace monkeybyte
