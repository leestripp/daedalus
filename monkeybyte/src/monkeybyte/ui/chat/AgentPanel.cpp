#include "monkeybyte/ui/chat/AgentPanel.h"

#include "monkeybyte/AppServices.h"
#include "monkeybyte/backend/ChimpFlowClient.h"
#include "monkeybyte/backend/ModelBridge.h"
#include "monkeybyte/backend/VoiceService.h"
#include "monkeybyte/ui/UiGuard.h"

#include <gtkmm/headerbar.h>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <workbench/CliAgents.h>
#include <workbench/ChatCommands.h>
#include <sstream>

#include <workbench/settings.h>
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
                const bool remember = engine_ == "icarus" && !command.starts_with("Vault request");
                if (remember && always_approved_commands_.contains(command)) {
                    respond(true);
                    return;
                }
                auto* dialog = gtk_alert_dialog_new(
                    "Review agent request");
                const std::string detail =
                    "Check the operation and its scope before approving.\n\n" +
                    command;
                gtk_alert_dialog_set_detail(GTK_ALERT_DIALOG(dialog), detail.c_str());
                const char* buttons[] = {"Deny", "Approve once", remember ? "Always" : nullptr, nullptr};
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
    goals_window_.hide();
    commands_.unparent();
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
    goals_button_.set_visible(engine_ != "opencode");
    // Changing a GTK list can select its first item synchronously.
    approval_changed_.block();
    if (engine_ == "icarus") {
        approval_dropdown_.set_model(Gtk::StringList::create({"Ask for approval", "Auto-approve"}));
        approval_dropdown_.set_selected(services_.store.get("agent.auto_approve") == "1" ? 1 : 0);
        approval_dropdown_.set_tooltip_text(
            "Icarus · Auto-approve allows commands, terminal input and all vault actions "
            "including secret disclosure and deletion without asking. "
            "Applies to all workspaces from the next message.");
    } else if (engine_ == "opencode") {
        approval_dropdown_.set_model(Gtk::StringList::create({"OpenCode policy"}));
        approval_dropdown_.set_selected(0);
        approval_dropdown_.set_tooltip_text("OpenCode can run tools without prompting. MonkeyByte forwards permission requests from OpenCode.");
    } else if (engine_ == "kimi") {
        approval_dropdown_.set_model(Gtk::StringList::create(
            {"Always ask", "Ask when needed", "Never ask"}));
        const auto mode = services_.store.get("kimi.permission_mode");
        approval_dropdown_.set_selected(mode == "auto" ? 2 : mode == "yolo" ? 1 : 0);
        approval_dropdown_.set_tooltip_text(
            "Kimi Code · Ask when needed approves routine actions and asks about sensitive ones. "
            "Never ask handles even sensitive tool approvals without prompting. "
            "Applies to all workspaces from the next message. Never ask includes vault disclosure and deletion.");
    } else {
        approval_dropdown_.set_model(Gtk::StringList::create({"Ask when needed", "Never ask"}));
        approval_dropdown_.set_tooltip_text(
            "Codex command approvals · Never ask blocks command escalation and allows vault "
            "access including secret disclosure and, when writable, deletion. "
            "Applies to all workspaces from the next message.");
        approval_dropdown_.set_selected(services_.store.get("codex.approval_policy") == "never" ? 1 : 0);
    }
    approval_changed_.unblock();
    steer_btn_.set_tooltip_text("Guide the active turn at its next safe point");
    if (discovering_ || processing_) return;
    discovering_ = true;
    const auto generation = ++catalog_generation_;
    const auto cwd = services_.files.workspace();
    std::thread([this,alive=alive_,generation,driver=engine_,cwd] {
        json rows = json::array(), limits;
        std::string error;
        try {
            auto result = workbench::AppSession::catalog(driver,cwd,&limits);
            if (result) rows = std::move(*result);
            else error = result.error();
        } catch (const std::exception &e) { error=e.what(); }
        Glib::signal_idle().connect_once([this,alive,generation,driver,rows=std::move(rows),limits=std::move(limits),error] {
            if (!*alive) return;
            ui_guard("CLI discovery",[&] {
                if (generation != catalog_generation_ || engine_ != driver) return;
                discovering_ = false;
                if (limits.is_object() && controller_)
                    controller_->usage_event(driver == "kimi" ? "kimi/limits" : "account/rateLimits/updated", limits);
                auto names = Gtk::StringList::create({});
                efforts_ = json::object();
                model_keys_ = json::object();
                unsigned selected = GTK_INVALID_LIST_POSITION;
                unsigned fallback = 0;
                auto saved = services_.store.get("agent.model."+engine_).value_or(
                    engine_=="icarus" ? services_.chat->get_string("selected-model").raw() : "");
                auto default_label = std::string(workbench::cli_agent(engine_)->label)+" default";
                if (engine_!="icarus" && engine_!="opencode") names->append(default_label);
                for (const auto &row : rows) {
                    auto label = row.at("label").get<std::string>();
                    if (engine_=="icarus" && row.at("default")) fallback = names->get_n_items();
                    if (label==saved) selected=names->get_n_items();
                    efforts_[label]=row.at("levels");
                    if (row.at("default") && engine_!="icarus") efforts_[default_label]=row.at("levels");
                    model_keys_[label]=row.at("id");
                    names->append(label);
                }
                updating_models_ = true;
                model_dropdown_.set_model(names);
                if (names->get_n_items())
                    model_dropdown_.set_selected(selected==GTK_INVALID_LIST_POSITION ? fallback : selected);
                updating_models_ = false;
                signal_model_changed_.emit(current_model_display());
                populate_thinking_levels();
                if (!error.empty()) show_error(error);
            });
        });
    }).detach();
    });
}

void AgentPanel::populate_thinking_levels() {
    ui_guard("populate_thinking_levels", [this] {
        auto display = current_model_display();
        auto names = Gtk::StringList::create({"Default"});
        unsigned selected = 0;
        auto key = engine_ == "icarus" ? "agent.thinking_level."+model_keys_.value(display,"") :
            engine_+".effort."+display;
        auto saved = services_.store.get(key).value_or("");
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
        if (engine_=="icarus")
            controller_->set_thinking_level(workbench::thinking_level_from_string(names->get_string(selected).raw()));
    });
}

void AgentPanel::apply_text_thinking_level(
    const std::string& model_name, workbench::ThinkingLevel level) {
    ui_guard("apply_text_thinking_level", [this, model_name, level] {
        if (engine_!="icarus") return;
        const auto display = current_model_display();
        auto& registry = workbench::SettingsStore::instance();
        const auto models = model_bridge::list_models(registry, services_.store);
        const auto current = std::find_if(
            models.begin(), models.end(), [&](const UiModel& model) {
                return model_bridge::display_name(model) == display;
            });
        if (current == models.end() || current->name != model_name) return;

        // Settings already persisted the choice. Update the header without
        // re-emitting its save handler, then apply it to the live agent.
        const Glib::ustring desired = workbench::to_string(level);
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
    if (engine_ != "icarus") {
        services_.store.set(engine_+".effort." + current_model_display(), label == "Default" ? "" : label.raw());
        return;
    }
    const auto level = workbench::thinking_level_from_string(label.raw());
    controller_->set_thinking_level(level); // applied on next agent build

    const auto key = model_keys_.value(current_model_display(),"");
    if (!key.empty())
        services_.store.set("agent.thinking_level." + key,
                            workbench::to_string(level));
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

    // Keep the selected label compact without truncating choices in the popup.
    for (auto* picker : {&engine_dropdown_, &model_dropdown_, &thinking_dropdown_,
                         &access_dropdown_, &approval_dropdown_}) {
        picker->set_list_factory(picker->get_factory());
        auto factory = Gtk::SignalListItemFactory::create();
        factory->signal_setup().connect([](const Glib::RefPtr<Gtk::ListItem>& item) {
            auto* label = Gtk::make_managed<Gtk::Label>();
            label->set_ellipsize(Pango::EllipsizeMode::END);
            label->set_xalign(0);
            item->set_child(*label);
        });
        const bool access = picker == &access_dropdown_;
        const bool approval = picker == &approval_dropdown_;
        factory->signal_bind().connect([this, access, approval](const Glib::RefPtr<Gtk::ListItem>& item) {
            auto value = std::dynamic_pointer_cast<Gtk::StringObject>(item->get_item());
            auto* label = dynamic_cast<Gtk::Label*>(item->get_child());
            if (label && value) {
                auto text = value->get_string();
                if (access && text == "Workspace write") text = "Workspace";
                if (approval && engine_ == "codex" && text == "Ask when needed") text = "On request";
                label->set_text(text);
                label->set_tooltip_text(value->get_string());
            }
        });
        picker->set_factory(factory);
    }
    engine_dropdown_.set_hexpand(true);
    access_dropdown_.set_hexpand(true);
    approval_dropdown_.set_hexpand(true);
    access_dropdown_.set_model(Gtk::StringList::create({"Read only", "Workspace write", "Full access"}));
    access_dropdown_.set_tooltip_text(
        "Full access disables the Codex sandbox. Commands can use all your account permissions, "
        "including sudo where available. Applies across workspaces from the next message.");
    const auto sandbox = services_.store.get("codex.sandbox");
    access_dropdown_.set_selected(sandbox == "danger-full-access" ? 2 :
                                  !sandbox || sandbox == "workspace-write" ? 1 : 0);
    access_dropdown_.property_selected().signal_changed().connect([this] {
        ui_guard("Codex access", [this] {
            const auto selected = access_dropdown_.get_selected();
            services_.store.set("codex.sandbox", selected == 2 ? "danger-full-access" :
                                selected == 1 ? "workspace-write" : "read-only");
        });
    });
    approval_changed_ = approval_dropdown_.property_selected().signal_changed().connect([this] {
        ui_guard("CLI approvals", [this] {
            const auto index = approval_dropdown_.get_selected();
            if (index == GTK_INVALID_LIST_POSITION) return;
            if (engine_ == "icarus")
                services_.store.set("agent.auto_approve", index == 1 ? "1" : "0");
            else if (engine_ == "kimi")
                services_.store.set("kimi.permission_mode", index == 2 ? "auto" : index == 1 ? "yolo" : "manual");
            else if (engine_ == "codex")
                services_.store.set("codex.approval_policy", index == 1 ? "never" : "on-request");
        });
    });
    engine_dropdown_.set_tooltip_text("Choose the CLI agent for this workspace");
    auto saved = services_.store.get("agent.engine").value_or("icarus");
    if (auto driver = workbench::cli_agent(saved); driver &&
        !Glib::find_program_in_path(driver->command).empty())
        engine_ = saved;
    else
        services_.store.set("agent.engine", engine_);
    refresh_engines();
    controller_->set_engine(engine_);
    engine_dropdown_.property_selected().signal_changed().connect([this] {
        ui_guard("change engine", [this] {
            auto index = engine_dropdown_.get_selected();
            if (refreshing_engines_ || index >= engine_ids_.size()) return;
            if (!select_engine(engine_ids_[index]))
                engine_dropdown_.set_selected(engine_index());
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
    // dropdown, visible when the CLI advertises levels.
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

        stop_btn_.set_child(*box);
    }
    stop_btn_.set_tooltip_text("Stop the current turn");
    stop_btn_.set_visible(false);
    stop_btn_.signal_clicked().connect([this] { ui_guard("stop agent", [this] { cancel_session(); }); });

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
    engines->append(engine_dropdown_);
    engines->append(stop_btn_);
    engines->append(volume_btn_);
    engines->append(clear_btn_);
    append(*engines);
    header->append(model_dropdown_);
    header->append(thinking_dropdown_);
    append(*header);
    auto* permissions = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 6);
    permissions->set_margin_start(12);
    permissions->set_margin_end(12);
    permissions->set_margin_bottom(8);
    permissions->append(access_dropdown_);
    permissions->append(approval_dropdown_);
    goals_button_.set_tooltip_text("Manage goals and follow-ups");
    goals_button_.signal_clicked().connect([this] { ui_guard("open goals", [this] { show_goals(); }); });
    permissions->append(goals_button_);
    append(*permissions);
    goal_strip_.set_ellipsize(Pango::EllipsizeMode::END);
    goal_strip_.set_xalign(0);
    goal_strip_.set_margin_start(14);
    goal_strip_.set_margin_end(14);
    goal_strip_.set_margin_bottom(6);
    goal_strip_.add_css_class("accent");
    goal_strip_.set_visible(false);
    append(goal_strip_);
    goals_window_.set_title("Agent goals");
    goals_window_.set_default_size(610, 700);
    goals_window_.set_hide_on_close(true);
    goals_window_.add_css_class("goal-manager");
    auto* goals_header = Gtk::make_managed<Gtk::HeaderBar>();
    goals_header->pack_start(refresh_goals_);
    goals_window_.set_titlebar(*goals_header);
    refresh_goals_.signal_clicked().connect([this] {
        ui_guard("refresh goals", [this] { goal_command("/goal status"); });
    });
    auto* layout = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::VERTICAL);
    auto* composer = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::VERTICAL, 8);
    composer->set_margin(20);
    auto* title = Gtk::make_managed<Gtk::Label>("New goal");
    title->add_css_class("goal-title");
    title->set_xalign(0);
    composer->append(*title);
    auto* input = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 8);
    goal_entry_.set_hexpand(true);
    input->append(goal_entry_);
    input->append(start_goal_);
    input->append(queue_goal_);
    start_goal_.add_css_class("suggested-action");
    start_goal_.signal_clicked().connect([this] { ui_guard("start goal", [this] { submit_goal(false); }); });
    queue_goal_.signal_clicked().connect([this] { ui_guard("queue goal", [this] { submit_goal(true); }); });
    composer->append(*input);
    goal_hint_.set_wrap(true);
    goal_hint_.set_xalign(0);
    goal_hint_.add_css_class("goal-detail");
    composer->append(goal_hint_);
    goal_error_.set_xalign(0);
    goal_error_.property_label().signal_changed().connect([this] {
        ui_guard("goal error", [this] { goal_error_.set_visible(!goal_error_.get_text().empty()); });
    });
    goal_error_.set_visible(false);
    composer->append(goal_error_);
    layout->append(*composer);
    layout->append(*Gtk::make_managed<Gtk::Separator>());
    goals_scroll_.set_vexpand(true);
    layout->append(goals_scroll_);
    goals_scroll_.set_policy(Gtk::PolicyType::NEVER, Gtk::PolicyType::AUTOMATIC);
    goals_rows_.set_margin(20);
    goals_scroll_.set_child(goals_rows_);
    goals_window_.set_child(*layout);
    goal_entry_.set_placeholder_text("Objective and completion criteria");
    goal_error_.set_wrap(true);
    goal_error_.add_css_class("error");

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

    // §Commands 2026-12-17. GtkBox's layout manager presents popover
    // children on allocation, including when filtering changes their size.
    commands_.set_parent(*bar);
    commands_.set_position(Gtk::PositionType::TOP);
    commands_.set_autohide(false);
    commands_.set_child(command_rows_);
    for (const auto& cmd : workbench::chat_commands) {
        auto* row = Gtk::make_managed<Gtk::Button>();
        auto* content = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 8);
        auto* name = Gtk::make_managed<Gtk::Label>(std::string(cmd.name));
        name->set_width_chars(9);
        name->set_xalign(0);
        name->add_css_class("monospace");
        content->append(*name);
        content->append(*Gtk::make_managed<Gtk::Label>(std::string(cmd.description)));
        row->set_child(*content);
        row->set_focusable(false);
        row->add_css_class("flat");
        row->signal_clicked().connect([this, name = std::string(cmd.name)] {
            ui_guard("chat command", [&] {
                input_.get_buffer()->set_text(name);
                input_.grab_focus();
                on_send();
            });
        });
        command_rows_.append(*row);
    }
    input_.get_buffer()->signal_changed().connect([this] {
        ui_guard("filter commands", [this] { filter_commands(); });
    });
    input_.property_has_focus().signal_changed().connect([this] {
        ui_guard("command focus", [this] {
            if (!input_.has_focus()) commands_.popdown();
            else filter_commands();
        });
    });

    // Enter sends, Shift+Enter newline
    auto keys = Gtk::EventControllerKey::create();
    keys->set_propagation_phase(Gtk::PropagationPhase::CAPTURE);
    keys->signal_key_pressed().connect(
        [this](guint keyval, guint, Gdk::ModifierType state) {
            if (static_cast<bool>(state & Gdk::ModifierType::SHIFT_MASK)) return false;
            bool handled = false;
            ui_guard("command key", [&] { handled = command_key(keyval); });
            if (handled) return true;
            if (keyval != GDK_KEY_Return && keyval != GDK_KEY_KP_Enter)
                return false;
            ui_guard("chat send", [this] { on_send(); });
            return true;
        },
        false);
    input_.add_controller(keys);

    send_btn_.set_name("agent-send");
    send_btn_.set_valign(Gtk::Align::END);
    send_btn_.set_label("Send");
    send_btn_.add_css_class("suggested-action");
    send_btn_.signal_clicked().connect([this] { ui_guard("send", [this] { on_send(); }); });

    steer_btn_.set_name("agent-steer");
    steer_btn_.set_valign(Gtk::Align::END);
    steer_btn_.set_label("Steer");
    steer_btn_.set_sensitive(false);
    steer_btn_.signal_clicked().connect([this] { on_steer(); });

    // §CHIMPFLOW — click-to-record, click-again-to-transcribe. The
    // transcript is inserted for review, never sent automatically.
    mic_btn_.set_valign(Gtk::Align::FILL);
    mic_btn_.set_icon_name("mb-microphone-symbolic");
    mic_btn_.set_tooltip_text("Start dictation");
    mic_btn_.signal_clicked().connect([this] { on_microphone(); });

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
    // A narration notification may already be queued on GTK when the
    // microphone or Stop is pressed. Only a newer turn or accepted steer may resume speech.
    marshal<std::uint64_t>(controller_->narration_started, [this](std::uint64_t serial) {
        narration_interrupted_ = serial <= muted_through_;
    });

    marshal<ChatState>(controller_->state_changed, [this](ChatState s) {
        // A previous turn's idle callback can arrive after another Send.
        if (s != controller_->state()) return;
        set_processing(s);
        if (s == ChatState::Idle || s == ChatState::Error)
            verifier_active_ = false;
        // §7.6 — the strip mirrors the agent state at all times.
        if (s == ChatState::Processing)
            show_activity(verifier_active_ ? "Validating…" : "Thinking…");
        else if (s == ChatState::Cancelling) show_activity("Cancelling…");
        else if (s == ChatState::Error) stop_activity("Error");
        else stop_activity("Ready");
    });

    marshal<bool>(controller_->verifier_active_changed, [this](bool active) {
        if (controller_->state() != ChatState::Processing) return;
        verifier_active_ = active;
        if (active)
            show_activity("Validating…");
        else if (controller_->state() == ChatState::Processing)
            show_activity("Thinking…");
    });

    marshal<std::string>(controller_->user_message_sent, [this](const std::string& text) {
        const std::string origin = ChatController::interactive_source();
        finalize_active_bubble();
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
        if (!narration_interrupted_) {
            for (const auto& chunk : speech_stream_.append(delta))
                services_.voice->speak(chunk);
        }
        conversation_view_->follow_tail();
    });

    marshal<nlohmann::json>(controller_->goals_changed, [this](const nlohmann::json& payload) {
        ui_guard("goal update", [&] {
            if (payload.at("engine") != engine_ ||
                payload.at("workspace") !=
                    std::filesystem::weakly_canonical(services_.files.workspace()).string())
                return;
            goals_state_ = payload.at("state");
            if (goals_state_.is_null())
                reset_goals();
            else
                render_goals();
        });
    });
    marshal<std::string>(controller_->agent_summary, [this](const std::string& summary) {
        finalize_active_bubble();
        conversation_model_.append_assistant(summary, "system:context-status");
        refresh_counts();
        conversation_view_->follow_tail();
    });

    marshal<ToolInfo>(controller_->progress_card, [this](const ToolInfo& card) {
        if (conversation_model_.update_tool(card)) return;
        finalize_active_bubble();
        add_tool_card(card);
    });

    marshal<std::string>(controller_->presentation_message, [this](const std::string& markdown) {
        finalize_active_bubble();
        conversation_model_.append_assistant(markdown);
        refresh_counts();
        conversation_view_->follow_tail();
    });

    marshal<std::string>(controller_->tell_user_message, [this](const std::string& msg) {
        finalize_active_bubble();
        conversation_model_.append_assistant(msg);
        if (!narration_interrupted_) services_.voice->speak(msg);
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
        finalize_active_bubble(); // Error text was never added to the speech stream.
        conversation_view_->follow_tail();
    });

    // §8 — forward live agent stats to the status bar.
    marshal<workbench::AgentStats>(controller_->stats_changed,
                                  [this](const workbench::AgentStats& s) {
        signal_stats_changed_.emit(s);
    });

    controller_->turn_request_received.connect([this, alive = alive_] {
        Glib::signal_idle().connect_once([this, alive] {
            if (*alive) controller_->run_pending_turn();
        });
    });

    marshal<std::string>(controller_->finished, [this](const std::string& reason) {
        if (controller_->state() == ChatState::Processing) {
            finalize_active_bubble();
            return;
        }
        stop_activity(reason == "cancelled" ? "Cancelled"
                      : reason == "error"   ? "Error"
                                            : "Done");
        finalize_turn();
        if (reason == "cancelled")
            conversation_model_.append_info("⚠️ Operation cancelled by user.");
        refresh_counts();
        conversation_view_->follow_tail();
    });

    // §7.6/§7.3/§7.8 — automatic and manual /compact feedback comes through
    // these signals. Icarus includes before/after token counts; Codex and Kimi
    // report completion without counts. marshal<> only fits single-arg signals, so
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
                add_info_bubble(before && after
                                    ? "🗜 Context compacted: " + kformat(static_cast<int>(before)) + " → " +
                                          kformat(static_cast<int>(after)) + " tokens"
                                    : "🗜 Context compacted successfully — conversation history summarized. "
                                      "You can continue chatting.");
                show_activity("Thinking…"); // the turn continues
            });
        });
}

void AgentPanel::wire_voice() {
    auto& voice = *services_.voice;
    voice.signal_speech_active_changed().connect([this, alive = alive_](bool) {
        if (*alive) ui_guard("speech stop button", [this] { refresh_stop_button(); });
    });
    voice.signal_dictation_state_changed().connect(
        [this, alive = alive_](DictationState state) {
            // VoiceService stopped playback before opening the microphone.
            if (*alive && state == DictationState::Recording) interrupt_narration();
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
    // Speech has its own lifetime. Even when the model already closed the
    // row, drain unspoken prose once before rendering or changing turns.
    auto remainder = speech_stream_.take_remainder();
    if (!remainder.empty()) services_.voice->speak(remainder);
    conversation_model_.finalize_active_assistant();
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
    set_processing(controller_->state());
}

void AgentPanel::set_processing(ChatState state) {
    const bool steering = state == ChatState::Processing;
    const bool processing = steering || state == ChatState::Cancelling;
    steer_btn_.set_sensitive(steering);
    if (steering) steer_btn_.add_css_class("suggested-action");
    else steer_btn_.remove_css_class("suggested-action");
    processing_ = processing;
    if (goals_window_.get_visible())
        render_goals();
    engine_dropdown_.set_sensitive(!processing);
    access_dropdown_.set_sensitive(!processing);
    approval_dropdown_.set_sensitive(!processing);
    model_dropdown_.set_sensitive(!processing);
    // Send stays available while a turn runs: mid-turn submissions queue
    // host-side. Only restore_history() temporarily disables it.
    refresh_stop_button();
    send_btn_.set_sensitive(!history_loading_);
}

void AgentPanel::refresh_stop_button() {
    stop_btn_.set_visible(processing_ || services_.voice->speech_active());
    stop_btn_.set_tooltip_text(processing_ ? "Stop the current turn and speech" : "Stop speech");
}

void AgentPanel::show_error(const std::string& message) {
    if (goals_window_.get_visible())
        goal_error_.set_text(message);
    error_banner_.set_text(message);
    error_banner_.set_visible(true);
}

void AgentPanel::filter_commands() {
    const auto buffer = input_.get_buffer();
    constexpr auto longest = std::ranges::max(workbench::chat_commands, {},
        [](const auto& cmd) { return cmd.name.size(); }).name.size();
    if (buffer->get_char_count() > static_cast<int>(longest) || buffer->get_char_count() == 0) {
        matches_.clear();
        commands_.popdown();
        return;
    }
    const auto prefix = buffer->get_text().raw();
    matches_.clear();
    selected_command_ = 0;
    auto* widget = command_rows_.get_first_child();
    for (const auto& cmd : workbench::chat_commands) {
        auto* row = static_cast<Gtk::Button*>(widget);
        widget = row->get_next_sibling();
        const bool match = prefix.starts_with('/') && cmd.available(engine_) && cmd.name.starts_with(prefix);
        row->set_visible(match);
        row->remove_css_class("suggested-action");
        if (match) matches_.push_back({row, std::string(cmd.name)});
    }
    if (matches_.empty() || !input_.has_focus()) {
        commands_.popdown();
        return;
    }
    matches_.front().button->add_css_class("suggested-action");
    if (!commands_.get_visible()) commands_.popup();
    else composer_bar_->queue_allocate();
}

bool AgentPanel::command_key(guint key) {
    if (!commands_.get_visible() || matches_.empty()) return false;
    if (key == GDK_KEY_Escape) {
        matches_.clear();
        commands_.popdown();
    } else if (key == GDK_KEY_Up || key == GDK_KEY_Down) {
        matches_[selected_command_].button->remove_css_class("suggested-action");
        selected_command_ = (selected_command_ + (key == GDK_KEY_Up ? matches_.size()-1 : 1)) % matches_.size();
        matches_[selected_command_].button->add_css_class("suggested-action");
    } else if (key == GDK_KEY_Tab || key == GDK_KEY_Return || key == GDK_KEY_KP_Enter) {
        auto name = matches_[selected_command_].name;
        input_.get_buffer()->set_text(name);
        matches_.clear();
        commands_.popdown();
        if (key != GDK_KEY_Tab) on_send();
    } else return false;
    return true;
}

bool AgentPanel::local_command(const std::string& text) {
    auto command = workbench::chat_command(text);
    std::ostringstream out;
    for (const auto& cmd : workbench::chat_commands) {
        if (engine_ == "opencode" && command == cmd.name && !cmd.available(engine_)) {
            add_info_bubble("This command is unavailable for " + engine_ + ".");
            return true;
        }
    }
    if (command == "/goals" || text == "/goal" || text == "/goal edit") {
        goals_window_.set_data("edit-current", text == "/goal edit" ? this : nullptr);
        show_goals();
        return true;
    }
    if (command == "/goal" && text == "/goal pause" && processing_) {
        cancel_session();
        return true;
    }
    if (command == "/help") {
        out << "Commands for " << engine_;
        for (auto& cmd : workbench::chat_commands)
            if (cmd.available(engine_)) out << '\n' << cmd.name << "  " << cmd.description;
    } else if (command == "/model") {
        out << "Current model: " << current_model_display();
        if (auto list = std::dynamic_pointer_cast<Gtk::StringList>(model_dropdown_.get_model()))
            for (guint i = 0; i < list->get_n_items(); ++i) out << "\n• " << list->get_string(i);
        if (!processing_) model_dropdown_.activate();
    } else if (command == "/status") {
        out << engine_ << " · " << current_model_display() << "\nUser turns: " << conversation_model_.user_turns()
            << " · Messages: " << conversation_model_.message_count();
        if (auto s = controller_->stats()) {
            if (s->response_tokens) out << "\nLast response tokens: " << *s->response_tokens;
            if (s->cache_read) out << " · Cached: " << *s->cache_read;
            if (engine_ == "icarus")
                out << "\nPrompt: " << s->prompt_tokens << " · Completion: " << s->completion_tokens
                    << " · Context limit: " << s->max_context_size << "\nIteration: " << s->iteration
                    << "/" << s->max_iterations << " · Tools completed: " << s->completed_tool_calls
                    << " · Failed: " << s->failed_tool_calls << "\nActive skills: " << s->active_skill_names.size()
                    << " · MCP servers: " << s->loaded_mcp_servers.size();
            for (const auto& limit : s->allowances)
                out << '\n' << limit.label << " remaining: " << limit.remaining << "%";
        }
    } else return false;
    add_info_bubble(out.str());
    return true;
}

void AgentPanel::on_send() {
    const auto text = input_.get_buffer()->get_text();
    if (text.empty()) return; // §7.5 — mid-turn sends queue, never block
    if (text.find_first_not_of(" \t\n\r") == Glib::ustring::npos) return;

    if (discovering_) {
        show_activity("Loading CLI models…");
        return;
    }
    if (history_loading_) {
        show_activity("Restoring conversation…");
        return;
    }

    error_banner_.set_visible(false);
    input_.get_buffer()->set_text("");
    if (local_command(text)) return;
    if (workbench::chat_command(text.raw()) == "/goal") {
        goal_command(text.raw());
        return;
    }
    controller_->send_message(text, current_model_display());
    // Activate in the Send handler, before GTK dispatches the next click.
    set_processing(controller_->state());
}

void AgentPanel::on_steer() {
    const auto text = input_.get_buffer()->get_text();
    if (text.empty()
        || text.find_first_not_of(" \t\n\r") == Glib::ustring::npos)
        return;

    if (steer(text)) {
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
    if (processing_ || history_loading_ || discovering_)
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

    if (local_command(text)) return {{"reason","done"}, {"ok",true}};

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
    set_processing(controller_->state());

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
        {"microphone", rect(mic_btn_)},
        {"steer", rect(steer_btn_)},
        {"send", rect(send_btn_)},
        {"input", rect(*input_scroller_)}};
    const auto regions_done = g_get_monotonic_time();
    const auto adjustment = conversation_view_->scroller().get_vadjustment();
    return {
        {"engine", engine_},
        {"command_matches", commands_.get_mapped() ? matches_.size() : 0},
        {"model", current_model_display()},
        {"access_visible", access_dropdown_.get_visible()},
        {"approval_visible", approval_dropdown_.get_visible()},
        {"approval_index", approval_dropdown_.get_selected()},
        {"approval_choices", approval_dropdown_.get_model()->get_n_items()},
        {"thinking_levels", efforts_.value(current_model_display(), json::array())},
        {"thinking",
         thinking_dropdown_.get_selected_item()
             ? std::dynamic_pointer_cast<const Gtk::StringObject>(thinking_dropdown_.get_selected_item())
                   ->get_string()
                   .raw()
             : ""},
        {"discovering", discovering_},
        {"model_size", conversation_model_.size()},
        {"revision", conversation_model_.revision()},
        {"user_turns", conversation_model_.user_turns()},
        {"message_count", conversation_model_.message_count()},
        {"history_loading", history_loading_},
        {"processing", processing_},
        {"goals_visible", goals_window_.get_visible()},
        {"goal_refresh_enabled", refresh_goals_.is_sensitive()},
        {"goal_summary", goal_strip_.get_text().raw()},
        {"goal_status", goals_state_.is_object() && goals_state_.at("goal").is_object()
                            ? goals_state_.at("goal").value("status", "")
                            : ""},
        {"steer_enabled", steer_btn_.is_sensitive()},
        {"steer_highlighted", steer_btn_.has_css_class("suggested-action")},
        {"following", conversation_view_->following()},
        {"unseen_count", conversation_view_->unseen_count()},
        {"bound_rows", bound_rows},
        {"visible_text", std::move(visible_text)},
        {"scroll",
         {{"value", adjustment->get_value()},
          {"upper", adjustment->get_upper()},
          {"page_size", adjustment->get_page_size()}}},
        {"regions", std::move(regions)},
        {"diagnostic_ms",
         {{"bound", (bound_done - started) / 1000.0},
          {"labels", (labels_done - bound_done) / 1000.0},
          {"regions", (regions_done - labels_done) / 1000.0},
          {"total", (regions_done - started) / 1000.0}}},
    };
}

std::string AgentPanel::current_model_display() const {
    if (auto item = model_dropdown_.get_selected_item())
        return std::dynamic_pointer_cast<const Gtk::StringObject>(item)->get_string();
    return {};
}

// Transient assistant-style note; not persisted to history (§7.8).
void AgentPanel::add_info_bubble(const std::string& text) {
    finalize_active_bubble();
    conversation_model_.append_info(text);
    conversation_view_->follow_tail();
}

void AgentPanel::interrupt_narration() {
    narration_interrupted_ = true;
    if (controller_) muted_through_ = controller_->narration_serial();
    speech_stream_.clear();
}

void AgentPanel::cancel_session() {
    interrupt_narration();
    services_.voice->stop_speech();
    if (controller_) controller_->cancel();
}

void AgentPanel::reset_agent() {
    reset_goals();
    interrupt_narration();
    services_.voice->stop_all();
    // Agent teardown only; chat AND the persisted daedalus session are
    // kept so the rebuilt agent resumes the visible conversation.
    if (controller_) controller_->clear(false);
}

void AgentPanel::clear_history() {
    reset_goals();
    ++history_generation_;
    history_loading_ = false;
    send_btn_.set_sensitive(true);
    interrupt_narration();
    services_.voice->stop_all();
    if (controller_) controller_->clear(true);
    stop_activity();
    conversation_view_->reset_for_workspace();
    conversation_model_.clear();
    refresh_counts();
    update_state_cache();
}

void AgentPanel::leave_workspace() {
    reset_goals();
    ++catalog_generation_;
    discovering_ = false;
    always_approved_commands_.clear();
    ++history_generation_;
    history_loading_ = false;
    send_btn_.set_sensitive(true);
    interrupt_narration();
    services_.voice->stop_all();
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
unsigned AgentPanel::engine_index() const {
    return std::ranges::find(engine_ids_, engine_) - engine_ids_.begin();
}

void AgentPanel::refresh_engines() {
    auto drivers = Gtk::StringList::create({});
    engine_ids_.clear();
    for (const auto& driver : workbench::cli_agents) {
        if (driver.protocol != workbench::Protocol::Icarus && engine_ != driver.id &&
            Glib::find_program_in_path(driver.command).empty()) continue;
        drivers->append(driver.label);
        engine_ids_.emplace_back(driver.id);
    }
    refreshing_engines_ = true;
    engine_dropdown_.set_model(drivers);
    engine_dropdown_.set_selected(engine_index());
    refreshing_engines_ = false;
}

bool AgentPanel::select_engine(const std::string& engine) {
    if (std::ranges::find(engine_ids_, engine) == engine_ids_.end()) return false;
    if (engine == engine_) return true;
    if (processing_ || controller_->state() == ChatState::Processing ||
        controller_->state() == ChatState::Cancelling) return false;
    leave_workspace();
    error_banner_.set_visible(false);
    ++catalog_generation_;
    model_keys_ = json::object();
    efforts_ = json::object();
    discovering_ = false;
    engine_ = engine;
    filter_commands();
    controller_->set_engine(engine_);
    services_.store.set("agent.engine",engine_);
    engine_changed_.emit();
    engine_dropdown_.set_selected(engine_index());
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
    conversation_model_.set_workspace(workspace);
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
        [this, alive = alive_, generation, workspace](
            const AgentHistoryLoader::Snapshot& snapshot, const std::string& error) mutable {
            if (!error.empty())
                Logger::instance().error(
                    "asynchronous history restore failed: " + error);
            // Prepare every logical display row on the loader worker. GTK only
            // receives the immutable prepared model and performs one splice.
            auto prepared = ConversationModel::prepare_history(snapshot, workspace);
            Glib::signal_idle().connect_once(
                [this, alive, generation,
                 error, prepared = std::move(prepared)]() mutable {
                    if (!*alive || generation != history_generation_) return;
                    if (error.starts_with("thread not loaded:"))
                        show_error("Couldn’t restore this conversation. Earlier messages may be missing from view.");
                    else if (!error.empty())
                        show_error(error);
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
    populate_models();
    interrupt_narration();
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
