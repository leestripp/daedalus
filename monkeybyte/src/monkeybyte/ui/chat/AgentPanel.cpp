#include "monkeybyte/ui/chat/AgentPanel.h"

#include "monkeybyte/AppServices.h"
#include "monkeybyte/backend/ChimpFlowClient.h"
#include "monkeybyte/backend/ModelBridge.h"
#include "monkeybyte/backend/VoiceService.h"
#include "monkeybyte/ui/chat/UserCommands.h"
#include "monkeybyte/ui/UiGuard.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <daedalus/ProviderPlugin.h>
#include <daedalus/ProviderRegistry.h>
#include <daedalus/settings.h>
#include <nlohmann/json.hpp>


namespace monkeybyte {

using nlohmann::json;

namespace {

// 950 → "950", 12800 → "12.8k", 250000 → "250k" (same style as StatusBar)
std::string kformat(int n) {
    char buf[32];
    if (n < 1000) std::snprintf(buf, sizeof(buf), "%d", n);
    else if (n < 10000) std::snprintf(buf, sizeof(buf), "%.1fk", n / 1000.0);
    else std::snprintf(buf, sizeof(buf), "%dk", (n + 500) / 1000);
    return buf;
}

} // namespace

AgentPanel::AgentPanel(AppServices& services)
    : Gtk::Box(Gtk::Orientation::VERTICAL), services_(services) {
    add_css_class("chat-panel");

    controller_ = std::make_unique<ChatController>(services_);

    // daedalus asks before running bash commands (auto_approve=false).
    // The request arrives on the agent thread; ask on the GTK main loop
    // and answer via respond(). Buttons: Deny (this run), Approve (run
    // once), Always (run and never prompt again for this exact command,
    // tracked in always_approved_commands_ for the panel's lifetime).
    controller_->set_approval_handler(
        [this](const std::string& command, std::function<void(bool)> respond) {
            Glib::signal_idle().connect_once([this, alive = alive_, command, respond = std::move(respond)]() mutable {
                if (!*alive) { respond(false); return; }
                // Set is only touched on the GTK main loop → no locking.
                if (engine_ == "icarus" && always_approved_commands_.contains(command)) {
                    respond(true);
                    return;
                }
                auto* dialog = gtk_alert_dialog_new(
                    "Review agent request");
                const std::string detail =
                    "Check the operation and its scope before approving.\n\n" +
                    command;
                gtk_alert_dialog_set_detail(GTK_ALERT_DIALOG(dialog), detail.c_str());
                const char* buttons[] = {"Deny", "Approve once", engine_ == "icarus" ? "Always" : nullptr, nullptr};
                gtk_alert_dialog_set_buttons(GTK_ALERT_DIALOG(dialog), buttons);
                gtk_alert_dialog_set_cancel_button(GTK_ALERT_DIALOG(dialog), 0);
                gtk_alert_dialog_set_default_button(GTK_ALERT_DIALOG(dialog), 0);
                // Heap context so the async callback can both answer the
                // gate and record an "Always" choice.
                struct ApprovalRequest {
                    AgentPanel* self;
                    std::shared_ptr<bool> alive;
                    std::string command;
                    std::function<void(bool)> respond;
                };
                auto* req = new ApprovalRequest{
                    this, alive_, command, std::move(respond)};
                // get_root() yields the gtkmm WRAPPER, not the GObject;
                // GTK_WINDOW(get_root()) type-puns C++ memory, fails the
                // runtime type check (GLib critical) and yields NULL —
                // the alert then maps detached and can hide behind the
                // main window while the agent gate waits forever.
                auto* root_win = dynamic_cast<Gtk::Window*>(get_root());
                GtkWindow* parent =
                    root_win ? GTK_WINDOW(root_win->gobj()) : nullptr;
                gtk_alert_dialog_choose(
                    GTK_ALERT_DIALOG(dialog), parent, nullptr,
                    [](GObject* source, GAsyncResult* result, gpointer data) {
                        std::unique_ptr<ApprovalRequest> req(
                            static_cast<ApprovalRequest*>(data));
                        const int choice = gtk_alert_dialog_choose_finish(
                            GTK_ALERT_DIALOG(source), result, nullptr);
                        // 0 = Deny, 1 = Approve, 2 = Always; dismissal (-1)
                        // counts as Deny.
                        if (choice == 2 && *req->alive)
                            req->self->always_approved_commands_.insert(
                                req->command);
                        req->respond(choice >= 1);
                    },
                    req);
                g_object_unref(dialog);
            });
        });

    build_header();
    build_conversation();
    build_input();
    wire_controller();
    wire_voice();
    update_state_cache();
    state_cache_timer_ = Glib::signal_timeout().connect(
        [this] {
            update_state_cache();
            return true;
        },
        50);
    restore_history();
}

AgentPanel::~AgentPanel() {
    state_cache_timer_.disconnect();
    ++history_generation_;
    *alive_ = false;
    services_.voice->stop_all();
}

// (Re)fill the model dropdown from the settings store, preserving the
// current selection when possible (§7.1).
void AgentPanel::populate_models() {
    ui_guard("populate_models", [this] {
    access_dropdown_.set_visible(engine_ == "codex");
    approval_dropdown_.set_visible(engine_ == "codex");
    thinking_dropdown_.set_visible(engine_ != "codex");
    if (engine_ == "codex") {
        updating_models_ = true;
        auto names = Gtk::StringList::create({"Codex default"});
        unsigned index = 0;
        auto saved = services_.store.get("agent.model.codex").value_or("");
        for (const auto& model : codex_models_) {
            names->append(model);
            if (saved == model) index = names->get_n_items()-1;
        }
        model_dropdown_.set_model(names);
        model_dropdown_.set_selected(index);
        updating_models_ = false;
        signal_model_changed_.emit(current_model_display());
        populate_thinking_levels();
        if (!discovering_ && codex_models_.empty()) {
            discovering_ = true;
            std::thread([this, alive = alive_] {
                std::vector<std::string> names;
                json efforts = json::object();
                std::string error;
                try {
                    auto models = daedalus::AppSession::models(true);
                    if (!models) error = models.error();
                    else for (const auto& model : *models)
                        if (model.is_object() && model.contains("model") && model["model"].is_string())
                        {
                            auto id = model["model"].get<std::string>();
                            names.push_back(id);
                            if (model.contains("supportedReasoningEfforts"))
                                for (const auto& level : model["supportedReasoningEfforts"])
                                    if (level.contains("reasoningEffort") && level["reasoningEffort"].is_string())
                                        efforts[id].push_back(level["reasoningEffort"]);
                        }
                } catch (const std::exception& e) { error = e.what(); }
                Glib::signal_idle().connect_once([this, alive, names = std::move(names), efforts = std::move(efforts), error] {
                    if (!*alive) return;
                    ui_guard("Codex discovery", [&] {
                        discovering_ = false;
                        codex_models_ = names;
                        efforts_ = efforts;
                        if (engine_ != "codex") return;
                        if (!error.empty()) show_error(error);
                        if (!names.empty() && !processing_) populate_models();
                    });
                });
            }).detach();
        }
        return;
    }
    std::string current;
    if (auto item = model_dropdown_.get_selected_item())
        current = std::dynamic_pointer_cast<Gtk::StringObject>(item)->get_string();
    if (current.empty())
        current = services_.chat->get_string("selected-model");

    current = services_.store.get("agent.model." + engine_).value_or(current);
    const auto models = model_bridge::list_models(
        daedalus::SettingsStore::instance(), services_.store);
    auto names = Gtk::StringList::create({});
    unsigned selected = GTK_INVALID_LIST_POSITION;
    unsigned default_idx = 0;
    for (const auto& m : models) {
        const std::string display = model_bridge::display_name(m);
        names->append(display);
        const auto idx = names->get_n_items() - 1;
        if (display == current) selected = idx;
        if (m.is_default) default_idx = idx;
    }

    // Avoid spurious selected-model emissions while the model list is swapped.
    updating_models_ = true;
    model_dropdown_.set_model(names);
    if (selected != GTK_INVALID_LIST_POSITION)
        model_dropdown_.set_selected(selected);
    else if (names->get_n_items() > 0)
        model_dropdown_.set_selected(default_idx);
    updating_models_ = false;

    // Announce the effective selection so the status bar stays in sync after
    // initial population or when the list changes (e.g. from Settings).
    if (auto item = model_dropdown_.get_selected_item()) {
        const auto display =
            std::dynamic_pointer_cast<Gtk::StringObject>(item)->get_string();
        signal_model_changed_.emit(display);
    }
    populate_thinking_levels(); // levels are per-model (§ThinkingLevel)
    });
}

// §ThinkingLevel — (re)fill the thinking dropdown for the selected model.
// Always visible: a model without thinking support gets a single "None"
// entry (inert — daedalus silently ignores the setting for it).
void AgentPanel::populate_thinking_levels() {
    ui_guard("populate_thinking_levels", [this] {
    const std::string display = current_model_display();
    if (engine_ == "codex") {
        auto names = Gtk::StringList::create({"Default"});
        unsigned selected = 0;
        auto saved = services_.store.get("codex.effort." + display).value_or("");
        if (efforts_.contains(display)) {
            for (const auto& entry : efforts_.at(display)) {
                names->append(entry.get<std::string>());
                if (entry == saved) selected = names->get_n_items()-1;
            }
        }
        updating_thinking_ = true;
        thinking_dropdown_.set_model(names);
        thinking_dropdown_.set_selected(selected);
        thinking_dropdown_.set_visible(names->get_n_items()>1);
        updating_thinking_ = false;
        on_thinking_level_changed();
        return;
    }
    auto& registry = daedalus::SettingsStore::instance();
    const auto levels =
        model_bridge::supported_thinking_levels(registry, services_.store, display);

    // Saved per-model selection (monkeybyte.db kv "agent.thinking_level.<model>").
    std::string saved = "Default";
    const auto models = model_bridge::list_models(registry, services_.store);
    const auto m = std::find_if(models.begin(), models.end(), [&](const UiModel& u) {
        return model_bridge::display_name(u) == display;
    });
    if (m != models.end())
        saved = services_.store.get("agent.thinking_level." + m->name).value_or("Default");

    auto names = Gtk::StringList::create({});
    unsigned selected = GTK_INVALID_LIST_POSITION;
    if (levels.empty()) {
        names->append("None");
    } else {
        names->append("Default");
        for (const auto l : levels) names->append(daedalus::to_string(l));
    }
    for (unsigned i = 0; i < names->get_n_items(); ++i) {
        if (names->get_string(i) == saved) {
            selected = i;
            break;
        }
    }

    // Avoid spurious emissions while the list is swapped (§7.1 pattern).
    updating_thinking_ = true;
    thinking_dropdown_.set_model(names);
    thinking_dropdown_.set_selected(
        selected != GTK_INVALID_LIST_POSITION ? selected : 0);
    updating_thinking_ = false;

    // Sync the controller with the effective selection (a saved level that
    // is no longer offered snaps back to the first entry).
    on_thinking_level_changed();
    });
}

void AgentPanel::apply_text_thinking_level(
    const std::string& model_name, daedalus::ThinkingLevel level) {
    ui_guard("apply_text_thinking_level", [this, model_name, level] {
        const auto display = current_model_display();
        auto& registry = daedalus::SettingsStore::instance();
        const auto models = model_bridge::list_models(registry, services_.store);
        const auto current = std::find_if(
            models.begin(), models.end(), [&](const UiModel& model) {
                return model_bridge::display_name(model) == display;
            });
        if (current == models.end() || current->name != model_name) return;

        // Settings already persisted the choice. Update the header without
        // re-emitting its save handler, then apply it to the live agent.
        const Glib::ustring desired = daedalus::to_string(level);
        const auto dropdown_model = thinking_dropdown_.get_model();
        updating_thinking_ = true;
        if (dropdown_model) {
            for (unsigned i = 0; i < dropdown_model->get_n_items(); ++i) {
                const auto item = std::dynamic_pointer_cast<Gtk::StringObject>(
                    dropdown_model->get_object(i));
                if (item && item->get_string() == desired) {
                    thinking_dropdown_.set_selected(i);
                    break;
                }
            }
        }
        updating_thinking_ = false;
        controller_->set_thinking_level(level);
    });
}

void AgentPanel::on_thinking_level_changed() {
    if (updating_thinking_) return;
    ui_guard("on_thinking_level_changed", [this] {
    auto item = thinking_dropdown_.get_selected_item();
    if (!item) return;
    const auto label = std::dynamic_pointer_cast<Gtk::StringObject>(item)->get_string();
    if (engine_ == "codex") {
        services_.store.set("codex.effort." + current_model_display(), label == "Default" ? "" : label.raw());
        return;
    }
    const auto level = daedalus::thinking_level_from_string(label.raw());
    controller_->set_thinking_level(level); // applied on next agent build

    const std::string display = current_model_display();
    auto& registry = daedalus::SettingsStore::instance();
    const auto models = model_bridge::list_models(registry, services_.store);
    const auto m = std::find_if(models.begin(), models.end(), [&](const UiModel& u) {
        return model_bridge::display_name(u) == display;
    });
    if (m != models.end())
        services_.store.set("agent.thinking_level." + m->name,
                            daedalus::to_string(level));
    });
}

// Marshal worker-thread controller signals onto the GTK main loop.
// The alive_ guard drops callbacks that land after the panel is gone
// (shutdown mid-turn): the widgets they would touch are already destroyed.
template <typename T>
void AgentPanel::marshal(sigc::signal<void(T)>& sig, std::function<void(T)> handler) {
    sig.connect([this, alive = alive_, handler = std::move(handler)](T value) {
        Glib::signal_idle().connect_once(
            [this, alive, handler, value = std::move(value)]() mutable {
                if (!*alive) return;
                handler(std::move(value));
            });
    });
}

// ── header (§7.1) ───────────────────────────────────────────────────
void AgentPanel::build_header() {
    auto* header = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 8);
    header->add_css_class("chat-header");

    auto* title = Gtk::make_managed<Gtk::Label>("Agent");
    title->set_halign(Gtk::Align::START);

    access_dropdown_.set_model(Gtk::StringList::create({"Read only", "Workspace write", "Full access"}));
    access_dropdown_.set_tooltip_text(
        "Full access disables the Codex sandbox. Commands can use all your account permissions, "
        "including sudo where available. Applies across workspaces from the next message.");
    const auto sandbox = services_.store.get("codex.sandbox");
    access_dropdown_.set_selected(sandbox == "danger-full-access" ? 2 :
                                  sandbox == "workspace-write" ? 1 : 0);
    access_dropdown_.property_selected().signal_changed().connect([this] {
        ui_guard("Codex access", [this] {
            const auto selected = access_dropdown_.get_selected();
            services_.store.set("codex.sandbox", selected == 2 ? "danger-full-access" :
                                selected == 1 ? "workspace-write" : "read-only");
        });
    });
    approval_dropdown_.set_model(Gtk::StringList::create({"Ask when needed", "Never ask"}));
    approval_dropdown_.set_tooltip_text(
        "Codex command approvals · Never ask blocks actions that require extra permissions. "
        "Applies to all workspaces from the next message.");
    approval_dropdown_.set_selected(services_.store.get("codex.approval_policy") == "never" ? 1 : 0);
    approval_dropdown_.property_selected().signal_changed().connect([this] {
        ui_guard("Codex approvals", [this] {
            services_.store.set("codex.approval_policy", approval_dropdown_.get_selected() == 1 ?
                                "never" : "on-request");
        });
    });
    engine_dropdown_.set_model(Gtk::StringList::create({"Icarus", "Codex"}));
    engine_dropdown_.set_tooltip_text("Agent engine · Codex uses its own login and sandbox");
    auto saved = services_.store.get("agent.engine").value_or("icarus");
    if (saved == "icarus" || saved == "codex") engine_ = saved;
    engine_dropdown_.set_selected(engine_ == "codex" ? 1 : 0);
    controller_->set_engine(engine_);
    engine_dropdown_.property_selected().signal_changed().connect([this] {
        ui_guard("change engine", [this] {
            auto index = engine_dropdown_.get_selected();
            if (!select_engine(index == 1 ? "codex" : "icarus"))
                engine_dropdown_.set_selected(engine_ == "codex" ? 1 : 0);
        });
    });
    model_dropdown_.set_hexpand(true);
    populate_models();
    model_dropdown_.property_selected().signal_changed().connect([this] {
        if (updating_models_) return;
        auto item = model_dropdown_.get_selected_item();
        if (!item) return;
        const auto display =
            std::dynamic_pointer_cast<Gtk::StringObject>(item)->get_string();
        signal_model_changed_.emit(display);
        ui_guard("save engine model", [&] { services_.store.set("agent.model." + engine_, display); });
        // §ThinkingLevel — the level list is per-model; refill + restore.
        populate_thinking_levels();
    });

    // §ThinkingLevel — per-model thinking-level picker, right of the model
    // dropdown; always visible (unsupported models show a single "None").
    thinking_dropdown_.set_tooltip_text("Thinking level");
    thinking_dropdown_.property_selected().signal_changed().connect(
        [this] { on_thinking_level_changed(); });

    // Re-populate when the panel is shown again (e.g. after adding a model
    // in Settings) — the dropdown is stale otherwise.
    signal_map().connect([this] {
        populate_models();
        // §RESTORE-RETRY — the constructor-time restore may have found no
        // workspace or model yet (fresh project picked after startup, model
        // configured in Settings); the map is the first moment both are
        // certain to be ready. Skipped when history already rendered so a
        // live conversation is never rebuilt.
        if (conversation_model_.message_count() == 0 && !history_loading_) restore_history();
    });

    {
        auto* box = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 6);
        auto* icon = Gtk::make_managed<Gtk::Image>();
        icon->set_from_icon_name("mb-stop-symbolic");
        icon->set_pixel_size(12);
        box->append(*icon);
        box->append(*Gtk::make_managed<Gtk::Label>("Stop"));
        stop_btn_.set_child(*box);
    }
    stop_btn_.set_tooltip_text("Stop the current turn");
    stop_btn_.set_visible(false);
    stop_btn_.signal_clicked().connect([this] { cancel_session(); });

    {
        auto* icon = Gtk::make_managed<Gtk::Image>();
        icon->set_from_icon_name("mb-trash-symbolic");
        icon->set_pixel_size(16);
        clear_btn_.set_child(*icon);
    }
    clear_btn_.set_tooltip_text("Clear chat");
    clear_btn_.signal_clicked().connect([this] { clear_history(); });

    build_volume_controls();

    auto* engines = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL,8);
    engines->add_css_class("chat-header");
    engines->append(*title);
    engines->append(engine_dropdown_);
    engines->append(access_dropdown_);
    engines->append(approval_dropdown_);
    append(*engines);
    header->append(model_dropdown_);
    header->append(thinking_dropdown_);
    header->append(stop_btn_);
    header->append(volume_btn_);
    header->append(clear_btn_);
    append(*header);

    // error banner (§7.2)
    error_banner_.add_css_class("error-banner");
    error_banner_.set_visible(false);
    error_banner_.set_wrap(true);
    append(error_banner_);
}

void AgentPanel::build_volume_controls() {
    volume_btn_.set_always_show_arrow(false);
    volume_btn_.set_tooltip_text("Speech volume");

    auto* contents = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::VERTICAL, 8);
    contents->set_margin(12);
    auto* heading = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 8);
    auto* title = Gtk::make_managed<Gtk::Label>("Speech volume");
    title->set_hexpand(true);
    title->set_halign(Gtk::Align::START);
    heading->append(*title);
    heading->append(volume_label_);
    contents->append(*heading);

    volume_scale_.set_range(0.0, 1.0);
    volume_scale_.set_increments(0.01, 0.1);
    volume_scale_.set_value(services_.voice->playback_volume());
    volume_scale_.set_size_request(180, -1);
    volume_scale_.set_tooltip_text("Speech volume");
    volume_scale_.signal_value_changed().connect([this] {
        if (updating_volume_) return;
        services_.voice->set_playback_volume(
            static_cast<float>(volume_scale_.get_value()));
        update_volume_controls();
    });
    contents->append(volume_scale_);

    mute_btn_.signal_clicked().connect([this] {
        services_.voice->toggle_playback_mute();
        updating_volume_ = true;
        volume_scale_.set_value(services_.voice->playback_volume());
        updating_volume_ = false;
        update_volume_controls();
    });
    contents->append(mute_btn_);

    auto* popover = Gtk::make_managed<Gtk::Popover>();
    popover->set_child(*contents);
    volume_btn_.set_popover(*popover);
    update_volume_controls();
}

void AgentPanel::update_volume_controls() {
    const float volume = services_.voice->playback_volume();
    const int percent = static_cast<int>(std::lround(volume * 100.0F));
    volume_label_.set_text(std::to_string(percent) + "%");
    mute_btn_.set_label(volume == 0.0F ? "Unmute" : "Mute");
    volume_btn_.set_icon_name(volume == 0.0F ? "mb-volume-muted-symbolic"
                              : volume < 0.5F ? "mb-volume-low-symbolic"
                                               : "mb-volume-high-symbolic");
}

// ── messages (§7.3) ─────────────────────────────────────────────────
void AgentPanel::build_conversation() {
    conversation_view_ = Gtk::make_managed<ConversationView>(conversation_model_);
    conversation_view_->set_vexpand(true);
    conversation_view_->set_hexpand(true);
    append(*conversation_view_);
}

// ── input bar (§7.5) ────────────────────────────────────────────────
void AgentPanel::build_input() {
    // §7.6 — activity strip: fixed above the input bar (outside the
    // scroller, so it can never be clipped). Always visible: the label
    // shows the current agent state ("Ready", "Thinking…", "Done", …)
    // and the spinner spins while a turn is running.
    activity_row_.set_name("agent-activity");
    activity_row_.add_css_class("chat-activity");
    activity_label_.add_css_class("muted");
    activity_label_.set_text("Ready");
    // Reserve the spinner's space even while stopped so the label
    // doesn't shift when a turn starts (an idle GtkSpinner measures 0).
    activity_spinner_.set_size_request(16, 16);
    activity_row_.append(activity_spinner_);
    activity_row_.append(activity_label_);
    append(activity_row_);

    auto* bar = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 8);
    composer_bar_ = bar;
    bar->set_name("agent-composer");
    bar->set_valign(Gtk::Align::END);
    bar->set_vexpand(false);
    bar->add_css_class("chat-input");

    auto* input_scroll = Gtk::make_managed<Gtk::ScrolledWindow>();
    input_scroller_ = input_scroll;
    input_scroll->set_name("agent-input-scroller");
    input_scroll->set_policy(Gtk::PolicyType::NEVER, Gtk::PolicyType::AUTOMATIC);
    input_scroll->set_hexpand(true);
    input_scroll->set_child(input_);
    input_.set_name("agent-input");
    input_.set_wrap_mode(Gtk::WrapMode::WORD_CHAR);
    input_.set_accepts_tab(false);
    input_scroll->set_min_content_height(32);
    input_scroll->set_max_content_height(120); // ~6 lines (§7.5)
    input_scroll->set_propagate_natural_height(true);

    // Enter sends, Shift+Enter newline
    auto keys = Gtk::EventControllerKey::create();
    keys->signal_key_pressed().connect(
        [this](guint keyval, guint, Gdk::ModifierType state) {
            if (keyval != GDK_KEY_Return && keyval != GDK_KEY_KP_Enter)
                return false;
            const bool shift = static_cast<bool>(state & Gdk::ModifierType::SHIFT_MASK);
            if (shift) return false; // let TextView insert the newline
            on_send();
            return true;
        },
        false);
    input_.add_controller(keys);

    send_btn_.set_name("agent-send");
    send_btn_.set_valign(Gtk::Align::END);
    send_btn_.set_label("Send");
    send_btn_.add_css_class("suggested-action");
    send_btn_.signal_clicked().connect([this] { on_send(); });

    steer_btn_.set_name("agent-steer");
    steer_btn_.set_valign(Gtk::Align::END);
    steer_btn_.set_label("Steer");
    steer_btn_.add_css_class("suggested-action");
    steer_btn_.set_tooltip_text(
        "Inject guidance into the running agent after its current tool-call batch");
    steer_btn_.set_sensitive(false);
    steer_btn_.signal_clicked().connect([this] { on_steer(); });

    // §READ-IMAGE — image attachment. Emits ![name](path) into the input,
    // which daedalus turns into an image_url part for vision models.
    attach_btn_.set_icon_name("mb-file-image-symbolic");
    attach_btn_.set_tooltip_text("Attach image");
    attach_btn_.signal_clicked().connect([this] { on_attach_image(); });

    // §CHIMPFLOW — click-to-record, click-again-to-transcribe. The
    // transcript is inserted for review, never sent automatically.
    mic_btn_.set_icon_name("mb-microphone-symbolic");
    mic_btn_.set_tooltip_text("Start dictation");
    mic_btn_.signal_clicked().connect([this] { on_microphone(); });

    // §7.8 — user command menu ("/init", "/compress", …)
    commands_btn_.set_label("/");
    commands_btn_.set_tooltip_text("Commands");
    auto* menu_box = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::VERTICAL, 2);
    menu_box->set_margin(6);
    for (const auto& cmd : user_commands()) {
        auto* row = Gtk::make_managed<Gtk::Button>();
        row->add_css_class("flat");
        auto* row_box = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 8);
        auto* name = Gtk::make_managed<Gtk::Label>("/" + cmd.name);
        auto* desc = Gtk::make_managed<Gtk::Label>(cmd.description);
        desc->add_css_class("muted");
        desc->set_wrap(true);
        row_box->append(*name);
        row_box->append(*desc);
        row->set_child(*row_box);
        row->signal_clicked().connect(
            [this, name = cmd.name] { run_command(name); });
        menu_box->append(*row);
    }
    auto* popover = Gtk::make_managed<Gtk::Popover>();
    popover->set_child(*menu_box);
    commands_btn_.set_popover(*popover);

    bar->append(commands_btn_);
    bar->append(attach_btn_);
    bar->append(mic_btn_);
    bar->append(*input_scroll);
    auto* send_stack = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::VERTICAL, 6);
    send_stack->set_valign(Gtk::Align::END);
    send_stack->append(steer_btn_);
    send_stack->append(send_btn_);
    bar->append(*send_stack);
    append(*bar);
}

// ── controller wiring ───────────────────────────────────────────────
void AgentPanel::wire_controller() {
    marshal<ChatState>(controller_->state_changed, [this](ChatState s) {
        set_processing(s == ChatState::Processing || s == ChatState::Cancelling);
        if (s == ChatState::Idle || s == ChatState::Error)
            verifier_active_ = false;
        steer_btn_.set_sensitive(s == ChatState::Processing && !verifier_active_);
        // §7.6 — the strip mirrors the agent state at all times.
        if (s == ChatState::Processing)
            show_activity(verifier_active_ ? "Validating…" : "Thinking…");
        else if (s == ChatState::Cancelling) show_activity("Cancelling…");
        else if (s == ChatState::Error) stop_activity("Error");
        else stop_activity("Ready");
    });

    marshal<bool>(controller_->verifier_active_changed, [this](bool active) {
        verifier_active_ = active;
        steer_btn_.set_sensitive(processing_ && !active);
        if (active)
            show_activity("Validating…");
        else if (controller_->state() == ChatState::Processing)
            show_activity("Thinking…");
    });

    marshal<std::string>(controller_->user_message_sent, [this](const std::string& text) {
        const std::string origin = ChatController::interactive_source();
        conversation_model_.append_user(text, origin);
        refresh_counts();
        // Own Send/Steer submissions always reveal their complete new row.
        conversation_view_->jump_to_latest();
    });

    marshal<std::string>(controller_->text_delta, [this](const std::string& delta) {
        activity_text_ = "Streaming…";
        poke_activity();
        conversation_model_.append_assistant_delta(delta);
        // §CHIMPFLOW-STREAM — speak complete sentences while the model is
        // still writing. The final bubble close flushes only the remainder.
        for (const auto& chunk : speech_stream_.append(delta))
            services_.voice->speak(chunk);
        conversation_view_->follow_tail();
    });

    marshal<std::string>(controller_->agent_summary, [this](const std::string& summary) {
        finalize_active_bubble();
        conversation_model_.append_assistant(summary, "system:context-status");
        refresh_counts();
        conversation_view_->follow_tail();
    });

    marshal<std::string>(controller_->tell_user_message, [this](const std::string& msg) {
        finalize_active_bubble();
        conversation_model_.append_assistant(msg);
        services_.voice->speak(msg);
        refresh_counts();
        conversation_view_->follow_tail();
    });

    marshal<ToolInfo>(controller_->tool_started,
                      [this](const ToolInfo& t) {
        activity_text_ = "Running " + t.name + "…";
        poke_activity();
        // §7.3 — interleave bubbles with tool cards: close the current
        // assistant bubble so its text stays above the cards and any text
        // streamed after the tool call opens a fresh bubble below them.
        finalize_active_bubble();
        // §7.3 — tell_user renders as an assistant bubble (tell_user_message
        // signal), so no tool card is created for it.
        if (t.name != "tell_user") add_tool_card(t);
    });
    marshal<ToolInfo>(controller_->tool_updated,
                      [this](const ToolInfo& t) {
        if (processing_) {
            if (t.done) activity_text_ = "Thinking…";
            poke_activity();
        }
        update_tool_card(t);
        if (!t.live_output.empty()) conversation_view_->follow_tail(); // follow live output
    });

    marshal<std::string>(controller_->error_message, [this](const std::string& msg) {
        show_error(msg);
        conversation_model_.append_assistant_delta(
            (conversation_model_.active_assistant_has_text() ? "\n❌ " : "❌ ") + msg);
        conversation_model_.finalize_active_assistant();
        conversation_view_->follow_tail();
    });

    // §8 — forward live agent stats to the status bar.
    marshal<daedalus::AgentStats>(controller_->stats_changed,
                                  [this](const daedalus::AgentStats& s) {
        signal_stats_changed_.emit(s);
    });

    controller_->turn_request_received.connect([this, alive = alive_] {
        Glib::signal_idle().connect_once([this, alive] {
            if (*alive) controller_->run_pending_turn();
        });
    });

    marshal<std::string>(controller_->finished, [this](const std::string& reason) {
        // §7.6 — resting state (emitted after state_changed, so it wins).
        stop_activity(reason == "cancelled" ? "Cancelled"
                      : reason == "error"   ? "Error"
                                            : "Done");
        finalize_turn();
        if (reason == "cancelled")
            conversation_model_.append_info("⚠️ Operation cancelled by user.");
        refresh_counts();
        conversation_view_->follow_tail();
    });

    // §7.6/§7.3/§7.8 — context compression feedback (daedalus 90% loop and
    // manual /compress both come through these signals): the strip explains
    // the silent summary stretch; the done event leaves a permanent note
    // with the before/after token counts (§8 status bar refreshes itself
    // via the stats signal). marshal<> only fits single-arg signals, so
    // these two are idle-dispatched by hand.
    controller_->compacting.connect([this, alive = alive_] {
        Glib::signal_idle().connect_once([this, alive] {
            if (*alive) show_activity("Compacting…");
        });
    });
    controller_->compacted.connect(
        [this, alive = alive_](std::size_t before, std::size_t after) {
            Glib::signal_idle().connect_once([this, alive, before, after] {
                if (!*alive) return;
                add_info_bubble("🗜 Context compressed: " +
                                kformat(static_cast<int>(before)) + " → " +
                                kformat(static_cast<int>(after)) + " tokens");
                show_activity("Thinking…"); // the turn continues
            });
        });
}

void AgentPanel::wire_voice() {
    auto& voice = *services_.voice;
    voice.signal_dictation_state_changed().connect(
        [this, alive = alive_](DictationState state) {
            Glib::signal_idle().connect_once([this, alive, state] {
                if (*alive) update_microphone(state);
            });
        });
    voice.signal_dictation_text().connect(
        [this, alive = alive_](const std::string& text) {
            Glib::signal_idle().connect_once([this, alive, text] {
                if (!*alive) return;
                if (text.empty()) {
                    if (!processing_) stop_activity("No speech detected");
                    return;
                }
                // Review-before-send: dictation only edits the input buffer.
                input_.get_buffer()->insert_at_cursor(text);
                input_.grab_focus();
            });
        });
    voice.signal_error().connect([this, alive = alive_](const std::string& error) {
        Glib::signal_idle().connect_once([this, alive, error] {
            if (*alive) show_error(error);
        });
    });
    voice.signal_settings_changed().connect(
        [this, alive = alive_](const ChimpFlowSettings&) {
            Glib::signal_idle().connect_once([this, alive] {
                if (*alive) refresh_microphone();
            });
        });
    refresh_microphone();
}

void AgentPanel::on_microphone() {
    services_.voice->toggle_dictation();
}

void AgentPanel::refresh_microphone() {
    if (services_.voice->dictation_state() != DictationState::Idle) return;
    const auto config = services_.voice->settings();
    const bool enabled = config.enabled && config.dictation_enabled &&
                         !config.stt_model.empty() &&
                         !resolved_chimpflow_api_key(config).empty();
    mic_btn_.set_sensitive(enabled);
    mic_btn_.set_tooltip_text(
        enabled ? "Start dictation"
                : "Enable ChimpFlow, dictation, a scoped key and STT model in Settings");
}

void AgentPanel::update_microphone(DictationState state) {
    switch (state) {
    case DictationState::Idle:
        mic_btn_.remove_css_class("destructive-action");
        mic_btn_.set_icon_name("mb-microphone-symbolic");
        refresh_microphone();
        if (!processing_) stop_activity("Ready");
        break;
    case DictationState::Recording:
        mic_btn_.set_sensitive(true);
        mic_btn_.add_css_class("destructive-action");
        mic_btn_.set_icon_name("mb-record-symbolic");
        mic_btn_.set_tooltip_text("Stop and transcribe");
        if (!processing_) show_activity("Listening…");
        break;
    case DictationState::Transcribing:
        mic_btn_.set_sensitive(false);
        mic_btn_.remove_css_class("destructive-action");
        mic_btn_.set_icon_name("mb-synchronizing-symbolic");
        mic_btn_.set_tooltip_text("Transcribing…");
        if (!processing_) show_activity("Transcribing…");
        break;
    }
}

void AgentPanel::finalize_active_bubble() {
    if (conversation_model_.active_assistant_id() == 0) return;
    conversation_model_.finalize_active_assistant();
    services_.voice->speak(speech_stream_.take_remainder());
}

void AgentPanel::add_tool_card(const ToolInfo& info) {
    conversation_model_.append_tool(info);
    conversation_view_->follow_tail();
}

// §7.6 — activity strip (fixed above the input bar). Always visible: the
// label mirrors the agent state and the spinner spins while a turn runs.
void AgentPanel::show_activity(const std::string& text) {
    activity_text_ = text;
    poke_activity();
}

void AgentPanel::poke_activity() {
    activity_label_.set_text(activity_text_);
    activity_spinner_.start();
}

void AgentPanel::stop_activity(const std::string& idle_text) {
    activity_spinner_.stop();
    activity_text_ = idle_text;
    activity_label_.set_text(idle_text);
}

void AgentPanel::update_tool_card(const ToolInfo& info) {
    conversation_model_.update_tool(info);
}
void AgentPanel::finalize_turn() {
    finalize_active_bubble();
    set_processing(false);
}

void AgentPanel::set_processing(bool processing) {
    processing_ = processing;
    engine_dropdown_.set_sensitive(!processing);
    access_dropdown_.set_sensitive(!processing);
    approval_dropdown_.set_sensitive(!processing);
    model_dropdown_.set_sensitive(!processing);
    if (!processing && engine_ == "codex" && !codex_models_.empty() &&
        model_dropdown_.get_model()->get_n_items() == 1) populate_models();
    // Send stays available while a turn runs: mid-turn submissions queue
    // host-side. Only restore_history() temporarily disables it. Stop mirrors
    // the worker state, including the short Cancelling phase.
    stop_btn_.set_visible(processing);
    send_btn_.set_sensitive(!history_loading_);
}

void AgentPanel::show_error(const std::string& message) {
    error_banner_.set_text(message);
    error_banner_.set_visible(true);
}

void AgentPanel::on_send() {
    const auto text = input_.get_buffer()->get_text();
    if (text.empty()) return; // §7.5 — mid-turn sends queue, never block
    if (text.find_first_not_of(" \t\n\r") == Glib::ustring::npos) return;

    if (engine_ == "codex" && discovering_) {
        show_activity("Loading Codex models…");
        return;
    }
    if (history_loading_) {
        // Keep the composer intact; neither a normal turn nor a slash command
        // may construct the live agent while its session is still being read.
        show_activity("Restoring conversation…");
        return;
    }

    // §7.8 — intercept user commands before they reach the agent.
    const std::string raw = text;
    if (auto cmd = parse_command(raw)) {
        input_.get_buffer()->set_text("");
        error_banner_.set_visible(false);
        run_command(*cmd);
        return;
    }
    if (looks_like_command(raw)) {
        input_.get_buffer()->set_text("");
        add_info_bubble("Unknown command " + raw + " — try /help");
        return;
    }

    error_banner_.set_visible(false);
    input_.get_buffer()->set_text("");
    controller_->send_message(text, current_model_display());
}

void AgentPanel::on_steer() {
    const auto text = input_.get_buffer()->get_text();
    if (text.empty()
        || text.find_first_not_of(" \t\n\r") == Glib::ustring::npos)
        return;

    if (controller_->steer_message(text)) {
        error_banner_.set_visible(false);
        input_.get_buffer()->set_text("");
    } else {
        // The turn may have ended between the click and submission. Keep the
        // composer intact so the user can send it as the next normal task.
        show_error("Steering is available only while the worker is running. "
                   "Use Send to queue your message.");
    }
}

nlohmann::json AgentPanel::send_message_sync(const std::string& text,
                                            const std::string& model,
                                            int timeout_s) {
    if (processing_ || history_loading_ || (engine_ == "codex" && discovering_))
        return {{"error", "chat is busy"}};
    if (text.empty() ||
        text.find_first_not_of(" \t\n\r") == std::string::npos)
        return {{"error", "empty text"}};

    // Optional model switch through the header dropdown, so the selection
    // persists and the status bar follows exactly like a manual pick.
    if (!model.empty()) {
        auto list = std::dynamic_pointer_cast<Gtk::StringList>(
            model_dropdown_.get_model());
        std::vector<std::string> available;
        bool found = false;
        if (list)
            for (guint i = 0; i < list->get_n_items(); ++i) {
                const std::string name = list->get_string(i);
                available.push_back(name);
                if (name == model) {
                    model_dropdown_.set_selected(i);
                    found = true;
                }
            }
        if (!found)
            return {{"error", "unknown model '" + model + "'"},
                    {"available", available}};
    }
    const std::string display = current_model_display();
    if (display.empty())
        return {{"error",
                "no model selected - configure one in Settings > Models"}};

    error_banner_.set_visible(false);

    // finished fires on the turn thread; capture under a mutex.
    std::mutex m;
    std::string reason;
    bool done = false;
    auto conn = controller_->finished.connect([&](const std::string& r) {
        std::lock_guard lock(m);
        reason = r;
        done = true;
    });

    controller_->send_message(text, display);

    // Nested main-context wait. A bare blocking iteration can sleep
    // forever when no source is ready (a turn that never finishes), so a
    // 50 ms timeout source guarantees the loop wakes — same
    // pattern as eval_page_json's freeze fix.
    auto* ctx = g_main_context_default();
    const gint64 deadline =
        g_get_monotonic_time() + static_cast<gint64>(timeout_s) * G_USEC_PER_SEC;
    const guint waker = g_timeout_add(
        50, G_SOURCE_FUNC(+[] { return G_SOURCE_CONTINUE; }), nullptr);
    while (true) {
        {
            std::lock_guard lock(m);
            if (done) break;
        }
        if (g_get_monotonic_time() >= deadline) break;
        g_main_context_iteration(ctx, TRUE);
    }
    g_source_remove(waker);
    conn.disconnect();

    nlohmann::json out = {{"model", display}};
    {
        std::lock_guard lock(m);
        if (done) out["reason"] = reason;
    }
    const std::string terr = controller_->last_terminal_error();
    if (!terr.empty()) out["terminal_error"] = terr;
    if (!out.contains("reason"))
        out["error"] = "timeout after " + std::to_string(timeout_s) +
                         "s (turn still running)";
    return out;
}

void AgentPanel::update_state_cache() const {
    auto snapshot = conversation_state();
    std::lock_guard lock(state_cache_mutex_);
    state_cache_ = std::move(snapshot);
}

nlohmann::json AgentPanel::cached_conversation_state() const {
    std::lock_guard lock(state_cache_mutex_);
    if (state_cache_.is_object()) return state_cache_;
    return {{"model_size", 0},
            {"message_count", 0},
            {"history_loading", true},
            {"processing", false},
            {"following", true},
            {"bound_rows", 0},
            {"visible_text", nlohmann::json::array()},
            {"regions", nlohmann::json::object()}};
}

nlohmann::json AgentPanel::conversation_state() const {
    const auto started = g_get_monotonic_time();
    const auto bound_rows = conversation_view_->bound_row_count();
    const auto bound_done = g_get_monotonic_time();
    auto visible_text = conversation_view_->mapped_label_text();
    const auto labels_done = g_get_monotonic_time();
    auto rect = [this](const Gtk::Widget& widget) {
        const auto bounds = widget.compute_bounds(*this);
        if (!bounds) return nlohmann::json{{"valid", false}};
        return nlohmann::json{{"valid", true},
                              {"x", bounds->get_x()},
                              {"y", bounds->get_y()},
                              {"width", bounds->get_width()},
                              {"height", bounds->get_height()}};
    };
    auto regions = nlohmann::json{
        {"transcript", rect(conversation_view_->scroller())},
        {"activity", rect(activity_row_)},
        {"composer", rect(*composer_bar_)},
        {"input", rect(*input_scroller_)}};
    const auto regions_done = g_get_monotonic_time();
    const auto adjustment = conversation_view_->scroller().get_vadjustment();
    return {
        {"engine",engine_},
        {"discovering",engine_ == "codex" && discovering_},
        {"model_size", conversation_model_.size()},
        {"revision", conversation_model_.revision()},
        {"user_turns", conversation_model_.user_turns()},
        {"message_count", conversation_model_.message_count()},
        {"history_loading", history_loading_},
        {"processing", processing_},
        {"following", conversation_view_->following()},
        {"unseen_count", conversation_view_->unseen_count()},
        {"bound_rows", bound_rows},
        {"visible_text", std::move(visible_text)},
        {"scroll", {{"value", adjustment->get_value()},
                    {"upper", adjustment->get_upper()},
                    {"page_size", adjustment->get_page_size()}}},
        {"regions", std::move(regions)},
        {"diagnostic_ms", {
            {"bound", (bound_done - started) / 1000.0},
            {"labels", (labels_done - bound_done) / 1000.0},
            {"regions", (regions_done - labels_done) / 1000.0},
            {"total", (regions_done - started) / 1000.0}}},
    };
}

// §READ-IMAGE — gated on the plugin's vision table so a text-only model
// gets a clear note here instead of daedalus silently dropping the image.
void AgentPanel::on_attach_image() {
    if (!current_model_supports_vision()) {
        add_info_bubble("The selected model (" + current_model_display() +
                        ") doesn't support image input.");
        return;
    }

    auto* toplevel = dynamic_cast<Gtk::Window*>(get_root());
    if (!toplevel) return;

    auto dialog = Gtk::FileDialog::create();
    dialog->set_title("Attach image");
    auto images = Gtk::FileFilter::create();
    images->set_name("Images");
    for (const char* mime : {"image/png", "image/jpeg", "image/gif",
                             "image/bmp", "image/webp"})
        images->add_mime_type(mime);
    auto any = Gtk::FileFilter::create();
    any->set_name("All files");
    any->add_pattern("*");
    auto filters = Gio::ListStore<Gtk::FileFilter>::create();
    filters->append(images);
    filters->append(any);
    dialog->set_filters(filters);
    dialog->set_default_filter(images);

    dialog->open(*toplevel, [this, dialog](Glib::RefPtr<Gio::AsyncResult>& result) {
        Glib::RefPtr<Gio::File> file;
        try {
            file = dialog->open_finish(result);
        } catch (const Gtk::DialogError&) {
            return; // cancelled
        } catch (const Glib::Error& e) {
            show_error(std::string("Attach image: ") + e.what());
            return;
        }
        if (!file) return;
        const std::string path = file->get_path();
        if (path.empty()) return; // non-local file — nothing daedalus can read
        const std::string name = Glib::path_get_basename(path);

        // Append on a fresh line when the input already has text; the
        // markdown stays visible and editable before sending.
        auto buffer = input_.get_buffer();
        std::string text = buffer->get_text();
        if (!text.empty() && text.back() != '\n') text += '\n';
        text += "![" + name + "](" + path + ")";
        buffer->set_text(text);
        input_.grab_focus();
    });
}

bool AgentPanel::current_model_supports_vision() {
    const std::string display = current_model_display();
    if (display.empty()) return true;

    auto& registry = daedalus::SettingsStore::instance();
    const auto models = model_bridge::list_models(registry, services_.store);
    const UiModel* model = nullptr;
    for (const auto& m : models)
        if (model_bridge::display_name(m) == display) { model = &m; break; }
    if (!model) return true; // unknown — let the API decide

    std::string host;
    for (const auto& prov : model_bridge::list_providers(registry))
        if (prov.name == model->provider) { host = prov.host; break; }

    const auto plugin =
        daedalus::ProviderRegistry::resolve(model->provider, host);
    if (!plugin) return true;
    for (const auto& info : plugin->known_models()) {
        const std::string& id = info.model_id;
        if (id.size() == model->model_id.size() &&
            std::equal(id.begin(), id.end(), model->model_id.begin(),
                       [](char x, char y) {
                           return std::tolower(static_cast<unsigned char>(x)) ==
                                  std::tolower(static_cast<unsigned char>(y));
                       }))
            return info.supports_vision;
    }
    return true; // not in the plugin table — assumed vision-capable
}

std::string AgentPanel::current_model_display() {
    if (auto item = model_dropdown_.get_selected_item())
        return std::dynamic_pointer_cast<Gtk::StringObject>(item)->get_string();
    return {};
}

// Transient assistant-style note; not persisted to history (§7.8).
void AgentPanel::add_info_bubble(const std::string& text) {
    conversation_model_.append_info(text);
    conversation_view_->follow_tail();
}

void AgentPanel::run_command(const std::string& name) {
    error_banner_.set_visible(false);
    // §7.5 — input is no longer disabled mid-turn, so commands are
    // reachable while the agent works. Most are idle-only (they inspect
    // or rebuild the session); /help is pure UI and /compress is
    // explicitly supported mid-turn by daedalus (§7.8).
    if (processing_ && name != "help" && name != "compress") {
        add_info_bubble("**/" + name + "** is only available while the agent "
                        "is idle — typed messages are queued and picked up "
                        "when the current turn ends.");
        return;
    }

    if (name == "clear") {
        clear_history();
        return;
    }
    if (name == "init") {
        // Base prompt mirrors the icarus CLI's /init (docs/cli.md §3);
        // handed to the agent as a normal message so Stop cancels it.
        // Plan.md P2: the project type tunes what AGENTS.md should cover
        // (a film workspace has no build commands; a C++ one does).
        std::string prompt =
            "Please analyze this project and create or update the "
            "AGENTS.md file. The file should include: project overview, "
            "tech stack, build and test commands, project structure, "
            "code style and conventions, and any other relevant "
            "information for AI coding agents. First explore the "
            "codebase (look at CMakeLists.txt, README, source files, "
            "etc.), then write a comprehensive AGENTS.md using the "
            "execute_bash tool.";
        const auto& ws = services_.files.workspace();
        if (!ws.empty()) {
            if (const auto* type =
                    services_.project_types.detect(ws.string())) {
                if (type->id == "film")
                    prompt =
                        "Please analyze this filmmaking project and create "
                        "or update the AGENTS.md file. The file should "
                        "include: project overview (script title, format, "
                        "genre, logline), document inventory (screenplays "
                        "in .fountain, treatments/shot lists/notes in "
                        "Markdown), project structure, the current draft "
                        "status, and any conventions an AI assistant should "
                        "follow (Fountain syntax for scripts, Markdown for "
                        "everything else). First explore the workspace "
                        "files, then write the AGENTS.md using the "
                        "execute_bash tool. Keep the existing "
                        "<!-- monkeybyte:type: film --> comment at the top "
                        "if one is present.";
                else if (type->id == "web")
                    prompt +=
                        " This is a web project: document package.json "
                        "scripts, the framework, and the dev/build/test "
                        "commands.";
                else if (type->id == "cpp")
                    prompt +=
                        " This is a C++ project: document the CMake "
                        "targets, C++ standard, and warning/test setup.";
                if (type->id != "film")
                    prompt +=
                        " Keep the <!-- monkeybyte:type: " + type->id +
                        " --> comment at the top if one is present.";
            }
        }
        controller_->send_message(prompt, current_model_display());
        return;
    }
    if (name == "compress") {
        if (!controller_->has_agent()) {
            add_info_bubble("Nothing to compress yet — start a session first.");
            return;
        }
        // §7.8 — daedalus compresses the history internally: immediately
        // when idle, at the current cycle's end mid-turn. The outcome
        // arrives via the strip ("Compacting…") and the compaction bubble
        // on success, or an error bubble when the request was rejected
        // (too short) / the summary call failed — compress_context()
        // returns false only for the up-front rejections, which carry
        // their own message.
        if (controller_->compress_context())
            add_info_bubble("🗜 Compression requested — daedalus is compressing "
                            "the context.");
        return;
    }
    if (name == "help") {
        std::string text = "Available commands:\n";
        for (const auto& c : user_commands())
            text += "- **/" + c.name + "** — " + c.description + "\n";
        add_info_bubble(text);
        return;
    }
    if (name == "usage") {
        const auto s = controller_->stats();
        if (!s) {
            add_info_bubble("No session yet — send a message first.");
            return;
        }
        std::string text;
        {
            char buf[256];
            std::snprintf(buf, sizeof(buf),
                          "Iteration %d/%d · tokens %d (prompt %d, completion %d) · "
                          "context %d/%d · tool calls %d done, %d failed",
                          s->iteration, s->max_iterations, s->total_tokens,
                          s->prompt_tokens, s->completion_tokens, s->total_tokens,
                          s->max_context_size, s->completed_tool_calls,
                          s->failed_tool_calls);
            text = buf;
        }
        // §ContextCache — server-side prompt-cache hits (only shown once the
        // provider actually reports any; §ProviderPlugins plugin name too).
        if (s->cached_tokens > 0)
            text += " · cached " + std::to_string(s->cached_tokens);
        if (const auto plugin = controller_->active_plugin(); !plugin.empty())
            text += " · plugin " + plugin;
        add_info_bubble(text);
        return;
    }
    if (name == "tools") {
        const auto tools = controller_->tools();
        if (tools.empty()) {
            add_info_bubble("No session yet — send a message first.");
            return;
        }
        std::string text = "Registered tools:\n";
        for (const auto& t : tools) text += "- **" + t.name + "** — " + t.description + "\n";
        add_info_bubble(text);
        return;
    }
    if (name == "skills") {
        const auto skills = controller_->skills();
        if (skills.empty()) {
            add_info_bubble("No skills loaded.");
            return;
        }
        std::string text = "Loaded skills:\n";
        for (const auto& s : skills) text += "- **" + s.name + "** — " + s.description + "\n";
        add_info_bubble(text);
        return;
    }
    if (name == "mcp") {
        const auto servers = controller_->mcp_servers();
        if (servers.empty()) {
            add_info_bubble("No MCP servers configured. Add them in Settings → MCP Servers.");
            return;
        }
        std::string text = "Configured MCP servers:\n";
        for (const auto& s : servers) text += "- " + s + "\n";
        add_info_bubble(text);
        return;
    }
    add_info_bubble("Unknown command /" + name + " — try /help");
}

void AgentPanel::cancel_session() {
    if (controller_) controller_->cancel();
}

void AgentPanel::reset_agent() {
    services_.voice->stop_all();
    // Agent teardown only; chat AND the persisted daedalus session are
    // kept so the rebuilt agent resumes the visible conversation.
    if (controller_) controller_->clear(false);
}

void AgentPanel::clear_history() {
    ++history_generation_;
    history_loading_ = false;
    send_btn_.set_sensitive(true);
    services_.voice->stop_all();
    speech_stream_.clear();
    if (controller_) controller_->clear(true);
    stop_activity();
    conversation_view_->reset_for_workspace();
    conversation_model_.clear();
    refresh_counts();
    update_state_cache();
}

void AgentPanel::leave_workspace() {
    always_approved_commands_.clear();
    ++history_generation_;
    history_loading_ = false;
    send_btn_.set_sensitive(true);
    services_.voice->stop_all();
    speech_stream_.clear();
    // Join and shut down the old agent BEFORE FileService changes roots, but
    // preserve that workspace's persisted conversation for the next visit.
    if (controller_) controller_->clear(false);
    stop_activity();
    conversation_view_->reset_for_workspace();
    conversation_model_.clear();
    refresh_counts();
    update_state_cache();
}

void AgentPanel::scroll_conversation(const std::string& destination) {
    if (destination == "latest") {
        conversation_view_->jump_to_latest();
    } else if (destination == "top") {
        conversation_view_->scroll_to_top();
    }
    update_state_cache();
    // ListView binds the newly exposed rows on the following frame. Publish a
    // second snapshot after that frame so read-only control clients never
    // retain the previous viewport until the periodic refresh happens.
    Glib::signal_timeout().connect_once(
        [this, alive = alive_] {
            if (*alive) update_state_cache();
        },
        100);
}

// Disk/JSON parsing runs on AgentHistoryLoader, which also projects logical
// rows. GTK performs one model splice; ListView binds visible rows lazily,
// independently of total history size.
bool AgentPanel::select_engine(const std::string& engine) {
    if (engine != "icarus" && engine != "codex") return false;
    if (engine == engine_) return true;
    if (processing_ || controller_->state() == ChatState::Processing ||
        controller_->state() == ChatState::Cancelling) return false;
    leave_workspace();
    error_banner_.set_visible(false);
    engine_ = engine;
    controller_->set_engine(engine_);
    services_.store.set("agent.engine",engine_);
    engine_dropdown_.set_selected(engine == "codex" ? 1 : 0);
    populate_models();
    restore_history();
    return true;
}

void AgentPanel::restore_history() {
    const auto generation = ++history_generation_;
    conversation_view_->reset_for_workspace();
    conversation_model_.clear();
    refresh_counts();

    const auto workspace = services_.files.workspace();
    if (workspace.empty()) {
        history_loading_ = false;
        send_btn_.set_sensitive(true);
        stop_activity();
        update_state_cache();
        return;
    }

    history_loading_ = true;
    send_btn_.set_sensitive(false);
    show_activity("Restoring conversation…");
    update_state_cache();
    controller_->restore_history(
        [this, alive = alive_, generation](
            const AgentHistoryLoader::Snapshot& snapshot, const std::string& error) mutable {
            if (!error.empty())
                Logger::instance().error(
                    "asynchronous history restore failed: " + error);
            // Prepare every logical display row on the loader worker. GTK only
            // receives the immutable prepared model and performs one splice.
            auto prepared = ConversationModel::prepare_history(snapshot);
            Glib::signal_idle().connect_once(
                [this, alive, generation,
                 error, prepared = std::move(prepared)]() mutable {
                    if (!*alive || generation != history_generation_) return;
                    if (!error.empty()) show_error(error);
                    conversation_model_.replace_history(std::move(prepared));
                    refresh_counts();
                    conversation_view_->restore_latest();
                    // Keep history_loading_ set until the tail follow has
                    // actually settled. Otherwise control clients can observe
                    // "loaded" while a large ListView jump is still queued,
                    // and a scroll/send issued then races the pending follow.
                    auto finish_restore = [this, alive, generation] {
                        if (!*alive || generation != history_generation_) return;
                        history_loading_ = false;
                        send_btn_.set_sensitive(true);
                        stop_activity("Ready");
                        refresh_counts();
                        update_state_cache();
                    };
                    if (!conversation_view_->tail_scroll_pending()) {
                        finish_restore();
                    } else {
                        Glib::signal_timeout().connect(
                            [this, alive, generation, finish_restore]() mutable {
                                if (!*alive || generation != history_generation_)
                                    return false;
                                if (conversation_view_->tail_scroll_pending())
                                    return true;
                                finish_restore();
                                return false;
                            },
                            16);
                    }
                });
        });
}

void AgentPanel::reload_history() {
    services_.voice->stop_all();
    restore_history();
}

void AgentPanel::refresh_counts() {
    const int users = conversation_model_.user_turns();
    const int msgs = conversation_model_.message_count();
    if (users != user_turns_ || msgs != total_messages_) {
        user_turns_ = users;
        total_messages_ = msgs;
        signal_counts_changed_.emit(user_turns_, total_messages_);
    }
}

} // namespace monkeybyte
