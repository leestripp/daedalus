#pragma once

#include "monkeybyte/ui/chat/ChatController.h"
#include "monkeybyte/backend/SpeechStream.h"
#include "monkeybyte/ui/chat/ConversationView.h"

#include <gtkmm.h>
#include <cstdint>
#include <nlohmann/json.hpp>
#include <memory>
#include <mutex>
#include <sigc++/sigc++.h>
#include <string>
#include <unordered_set>

namespace monkeybyte {

struct AppServices;
enum class DictationState;

// §7 — right-docked agent chat.
class AgentPanel : public Gtk::Box {
public:
    explicit AgentPanel(AppServices& services);
    ~AgentPanel() override;

    void cancel_session(); // §12.1 — safe when idle
    void clear_history();
    // Leave the current workspace without deleting its persisted session.
    void leave_workspace();
    void scroll_conversation(const std::string& destination);
    // §RESTORE-RETRY — re-run the session restore after teardown; used
    // when the workspace switches and the new workspace's history should
    // replace the current view. Safe when nothing was restored yet.
    void reload_history();
    bool approve_terminal(const std::string& input) { return controller_->approve_terminal(input); }
    bool select_engine(const std::string& engine);
    // Tear down the cached agent so the next message rebuilds it with
    // current settings (e.g. after MCP servers change). Chat is kept.
    void reset_agent();
    // Apply a level saved in Settings → Models when its model is also the
    // current chat model. Other models pick up their saved level on selection.
    void apply_text_thinking_level(const std::string& model_name,
                                   daedalus::ThinkingLevel level);

    // Extra context (e.g. editor selection) attached to outgoing messages.
    void set_context_provider(std::function<std::string()> provider) {
        controller_->set_context_provider(std::move(provider));
    }

    // Tools of the live agent session (empty when no session exists) —
    // used by Settings → Agent → Tools.
    std::vector<daedalus::ToolInfo> agent_tools() const {
        return controller_->tools();
    }

    // UiControl chat.send hook (§14 test surface): send a prompt as if
    // typed, optionally switching the header model dropdown to `model`
    // (display name, "" = keep current) first. Blocks on a nested main
    // loop (with a guaranteed-wake timeout source — see eval_page_json)
    // until the turn finishes or `timeout_s` elapses; the result carries
    // the model used, the done reason, and any terminal error text.
    nlohmann::json send_message_sync(const std::string& text,
                                     const std::string& model,
                                     int timeout_s);
    // Read-only UI-control diagnostics for layout/virtualization acceptance.
    // conversation_state() samples GTK widgets and must run on the main
    // thread; cached_conversation_state() is the thread-safe control-plane
    // view of the latest sample.
    nlohmann::json conversation_state() const;
    nlohmann::json cached_conversation_state() const;

    sigc::signal<void(const std::string&)> signal_model_changed() {
        return signal_model_changed_;
    }
    sigc::signal<void(int, int)> signal_counts_changed() {
        return signal_counts_changed_;
    }
    // §8 — live agent stats for the status bar (zeroed when no session).
    sigc::signal<void(const daedalus::AgentStats&)> signal_stats_changed() {
        return signal_stats_changed_;
    }

private:
    void build_header();
    void build_volume_controls();
    void update_volume_controls();
    void build_conversation();
    void build_input();
    void wire_controller();
    void wire_voice();
    void populate_models();
    // §ThinkingLevel — (re)fill the thinking-level dropdown for the
    // currently selected model and restore its saved level.
    void populate_thinking_levels();
    void on_thinking_level_changed();

    void finalize_active_bubble();
    void add_tool_card(const ToolInfo& info);
    void update_tool_card(const ToolInfo& info);
    void finalize_turn();
    void set_processing(bool processing);
    void show_error(const std::string& message);
    void on_send();
    void on_steer();
    // §READ-IMAGE — attach-button flow: vision gate, file dialog, then
    // the chosen path is appended to the input as ![name](path), which
    // daedalus's LLMClient turns into an image_url content part.
    void on_attach_image();
    // §CHIMPFLOW — click once to record, again to transcribe for review.
    void on_microphone();
    void update_microphone(DictationState state);
    void refresh_microphone();
    // Mirrors LLMClient::model_supports_vision(): consult the provider
    // plugin's static model table; unknown models are assumed capable.
    bool current_model_supports_vision();

    // §7.6 — activity strip: fixed above the input bar (outside the
    // scroller, so it can't be clipped). Always visible; the label shows
    // the current agent state and the spinner spins while a turn runs.
    void show_activity(const std::string& text);
    void poke_activity(); // activity advanced: refresh label + keep spinning
    void stop_activity(const std::string& idle_text = "Ready"); // turn over

    // §7.8 — user commands ("/init", "/compress", …)
    void run_command(const std::string& name);
    void add_info_bubble(const std::string& text); // transient, not persisted
    std::string current_model_display();

    void restore_history();
    void refresh_counts();
    void update_state_cache() const;

    template <typename T>
    void marshal(sigc::signal<void(T)>& sig, std::function<void(T)> handler);

    AppServices& services_;
    std::unique_ptr<ChatController> controller_;

    // Flipped false in the destructor: queued main-loop callbacks from
    // worker-thread controller signals check it before touching widgets
    // (the turn thread can outlive the panel on shutdown).
    std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);

    // header
    Gtk::DropDown engine_dropdown_;
    Gtk::DropDown access_dropdown_;
    Gtk::DropDown approval_dropdown_;
    nlohmann::json efforts_ = nlohmann::json::object();
    std::string engine_ = "icarus";
    std::vector<std::string> codex_models_;
    bool discovering_ = false;
    Gtk::DropDown model_dropdown_;
    Gtk::DropDown thinking_dropdown_; // §ThinkingLevel — per-model levels
    Gtk::Button stop_btn_, clear_btn_;
    Gtk::MenuButton volume_btn_;
    Gtk::Scale volume_scale_{Gtk::Orientation::HORIZONTAL};
    Gtk::Label volume_label_;
    Gtk::Button mute_btn_;
    bool updating_volume_ = false;

    // banner + virtualized transcript
    Gtk::Label error_banner_;
    ConversationModel conversation_model_;
    ConversationView* conversation_view_ = nullptr;

    // input
    Gtk::TextView input_;
    Gtk::Box* composer_bar_ = nullptr;
    Gtk::ScrolledWindow* input_scroller_ = nullptr;
    Gtk::Button send_btn_;
    Gtk::Button steer_btn_;
    Gtk::MenuButton commands_btn_; // §7.8 — "/" user commands
    Gtk::Button attach_btn_;       // §READ-IMAGE — image attachment
    Gtk::Button mic_btn_;          // §CHIMPFLOW — dictation toggle

    SpeechStreamSegmenter speech_stream_; // §CHIMPFLOW-STREAM
    bool processing_ = false;
    bool verifier_active_ = false;
    bool updating_models_ = false;
    bool updating_thinking_ = false; // suppress emissions during refill
    // §7.6 — activity strip (fixed above the input bar)
    Gtk::Box activity_row_{Gtk::Orientation::HORIZONTAL, 8};
    Gtk::Spinner activity_spinner_;
    Gtk::Label activity_label_;
    std::string activity_text_ = "Ready";

    // Persisted history is read and sanitized on AgentHistoryLoader. The
    // generation rejects results from a cleared or previous workspace.
    std::uint64_t history_generation_ = 0;
    bool history_loading_ = false;

    int user_turns_ = 0;
    int total_messages_ = 0;

    // Latest conversation_state() sample, published for thread-safe control
    // reads. Refreshed on the GTK thread; HTTP workers never touch widgets.
    mutable std::mutex state_cache_mutex_;
    mutable nlohmann::json state_cache_;
    sigc::connection state_cache_timer_;

    // Commands the user approved with "Always" — exact-match, scoped to
    // this panel's lifetime (session). Checked before prompting so these
    // never show the approval dialog again.
    std::unordered_set<std::string> always_approved_commands_;

    sigc::signal<void(const std::string&)> signal_model_changed_;
    sigc::signal<void(int, int)> signal_counts_changed_;
    sigc::signal<void(const daedalus::AgentStats&)> signal_stats_changed_;
};

} // namespace monkeybyte
