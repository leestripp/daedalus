#include "monkeybyte/ui/chat/AgentPanel.h"
#include "monkeybyte/ui/UiGuard.h"
#include <workbench/Goals.h>

namespace monkeybyte {
using nlohmann::json;
void AgentPanel::reset_goals() {
    ++goal_generation_;
    goals_window_.hide();
    goal_entry_.set_text("");
    goal_error_.set_text("");
    goals_state_ = nullptr;
    goal_strip_.set_visible(false);
}
void AgentPanel::show_goals() {
    if (auto* parent = dynamic_cast<Gtk::Window*>(get_root()))
        goals_window_.set_transient_for(*parent);
    render_goals();
    goals_window_.present();
    if (!processing_ || engine_ == "icarus")
        goal_command("/goals");
}
void AgentPanel::goal_command(std::string cmd) {
    if (history_loading_ || discovering_) {
        goal_error_.set_text("Wait for this conversation to finish loading.");
        return;
    }
    goal_error_.set_text("");
    if (cmd == "/goal pause" && processing_) {
        cancel_session();
        return;
    }
    auto send = [this, gen = goal_generation_, cmd, alive = alive_] {
        if (!*alive || gen != goal_generation_)
            return;
        error_banner_.set_visible(false);
        controller_->send_message(cmd, current_model_display());
    };
    const auto arg = cmd.find_first_not_of(" \t\r\n", 5);
    if (arg != cmd.npos)
        cmd = "/goal " + cmd.substr(arg);
    if (!cmd.starts_with("/goal clear") && !cmd.starts_with("/goal cancel") &&
        !cmd.starts_with("/goal replace") && !cmd.starts_with("/goal remove")) {
        send();
        return;
    }
    auto* dialog = gtk_alert_dialog_new("Confirm goal change");
    gtk_alert_dialog_set_detail(dialog, cmd.c_str());
    const char* buttons[] = {"Keep", "Confirm", nullptr};
    gtk_alert_dialog_set_buttons(dialog, buttons);
    gtk_alert_dialog_set_cancel_button(dialog, 0);
    gtk_alert_dialog_set_default_button(dialog, 0);
    using Callback = std::function<void()>;
    auto* parent = goals_window_.get_visible() ? &goals_window_ : dynamic_cast<Gtk::Window*>(get_root());
    gtk_alert_dialog_choose(
        dialog, parent ? parent->gobj() : nullptr, nullptr,
        [](GObject* source, GAsyncResult* result, gpointer data) {
            std::unique_ptr<Callback> callback(static_cast<Callback*>(data));
            if (gtk_alert_dialog_choose_finish(GTK_ALERT_DIALOG(source), result, nullptr) == 1)
                ui_guard("confirm goal", *callback);
        },
        new Callback(send));
    g_object_unref(dialog);
}
void AgentPanel::submit_goal(bool queue) {
    auto text = goal_entry_.get_text().raw();
    if (text.find_first_not_of(" \n\r\t") == text.npos) {
        goal_error_.set_text("Enter an objective for the new goal.");
        goal_entry_.grab_focus();
        return;
    }
    goal_command((queue ? "/goal next " : "/goal create ") + text);
}
void AgentPanel::render_goals() {
    const bool loaded = goals_state_.is_object();
    auto g = loaded ? goals_state_.at("goal") : json(nullptr);
    const bool has = g.is_object();
    const auto status = has ? g.value("status", "") : "";
    const auto objective = has ? g.value("objective", "") : "";
    goal_strip_.set_visible(has);
    std::string remaining;
    if (has && g.contains("tokenBudget") && g["tokenBudget"].is_number())
        remaining = std::to_string(std::max(0LL, g.value("tokenBudget", 0LL) - g.value("tokensUsed", 0LL))) +
                    " tokens left";
    goal_strip_.set_text("Goal · " + status + " · " + (remaining.empty() ? "" : remaining + " · ") + objective);
    goal_strip_.set_single_line_mode(true);
    goal_strip_.set_tooltip_text(objective);
    if (!goals_window_.get_visible() && !goals_window_.get_transient_for())
        return;
    auto& body = goals_rows_;
    while (auto* child = body.get_first_child())
        body.remove(*child);
    auto label = [](Gtk::Box& parent, std::string text, const char* style = "") {
        auto* l = Gtk::make_managed<Gtk::Label>(text);
        l->set_xalign(0);
        l->set_wrap(true);
        l->set_wrap_mode(Pango::WrapMode::WORD_CHAR);
        l->set_selectable(!*style);
        if (*style)
            l->add_css_class(style);
        parent.append(*l);
        return l;
    };
    auto row = [](Gtk::Box& parent) -> Gtk::Box& {
        auto* r = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 6);
        parent.append(*r);
        return *r;
    };
    auto button = [&](Gtk::Box& r, std::string title, std::string action, bool enabled = true,
                      Gtk::Entry* entry = nullptr) {
        auto* b = Gtk::make_managed<Gtk::Button>(title);
        b->set_sensitive(enabled);
        b->signal_clicked().connect([this, action, entry] {
            ui_guard("goal action", [&] {
                auto cmd = action;
                if (entry) {
                    auto text = entry->get_text().raw();
                    if (text.find_first_not_of(" \n\r\t") == text.npos) {
                        goal_error_.set_text("Enter a value in the highlighted field.");
                        entry->grab_focus();
                        return;
                    }
                    cmd += text;
                }
                goal_command("/goal " + cmd);
            });
        });
        r.append(*b);
        return b;
    };
    goals_window_.set_title("Goals · " + engine_);
    const bool can_start = !has || status == "complete";
    refresh_goals_.set_sensitive(!processing_ || engine_ == "icarus");
    start_goal_.set_visible(can_start);
    start_goal_.set_sensitive(loaded && !processing_);
    queue_goal_.set_sensitive(loaded);
    if (can_start)
        queue_goal_.remove_css_class("suggested-action");
    else
        queue_goal_.add_css_class("suggested-action");
    goal_hint_.set_text(!can_start ? "Queued goals start when the current goal completes."
                        : engine_ == "icarus" ? "Optional limits before the objective: --turns 5 --tokens 50000 --seconds 600"
                        : engine_ == "codex" ? "Optional limit before the objective: --tokens 50000"
                                             : "");
    goal_hint_.set_visible(!goal_hint_.get_text().empty());

    auto card = [&]() -> Gtk::Box& {
        auto* box = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::VERTICAL, 10);
        box->add_css_class("goal-card");
        body.append(*box);
        return *box;
    };
    auto editor = [&](Gtk::Box& box, Gtk::Box& controls, const std::string& text, std::string action, bool current) {
        auto* edit = Gtk::make_managed<Gtk::ToggleButton>("Edit");
        edit->set_hexpand(true);
        edit->set_halign(Gtk::Align::START);
        controls.append(*edit);
        auto* fields = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::VERTICAL, 8);
        fields->set_visible(false);
        auto* entry = Gtk::make_managed<Gtk::Entry>();
        entry->set_text(text);
        fields->append(*entry);
        auto& actions = row(*fields);
        button(actions, "Update", action, !processing_, entry);
        if (current && engine_ != "kimi" && status != "complete") {
            button(actions, "Replace", "replace ", !processing_, entry);
            edit->set_label("Edit goal & limits");
            auto& limits = row(*fields);
            auto* value = Gtk::make_managed<Gtk::Entry>();
            value->set_placeholder_text("Positive limit");
            value->set_input_purpose(Gtk::InputPurpose::DIGITS);
            limits.append(*value);
            button(limits, "Tokens", "budget ", !processing_, value);
            if (g.contains("tokenBudget") && g["tokenBudget"].is_number())
                button(actions, "Remove token limit", "budget off", !processing_ && status != "complete");
            if (engine_ == "icarus") {
                button(limits, "Turns", "limit ", !processing_, value);
                button(limits, "Seconds", "time ", !processing_, value);
            }
        }
        box.append(*fields);
        edit->signal_toggled().connect([edit, fields, entry] {
            ui_guard("toggle goal editor", [&] {
                fields->set_visible(edit->get_active());
                if (edit->get_active())
                    entry->grab_focus();
            });
        });
        if (current && goals_window_.get_data("edit-current"))
            edit->set_active(true);
    };
    if (!has)
        label(body, loaded ? "No current goal" : "Refresh to load this conversation’s goals", "goal-detail");
    if (has) {
        auto& current = card();
        current.add_css_class("current");
        auto& heading = row(current);
        label(heading, "Current goal", "goal-title")->set_hexpand(true);
        label(heading, status, "goal-badge");
        label(current, objective)->set_selectable(false);
        std::string metrics;
        for (auto [key, name] :
             {std::pair{"turnsUsed", "turns"}, {"tokensUsed", "tokens"}, {"timeUsedSeconds", "seconds"}}) {
            if (!g.contains(key) || !g[key].is_number())
                continue;
            if (!remaining.empty())
            metrics += "    ·    " + remaining;
        if (!metrics.empty())
                metrics += "    ·    ";
            metrics += g[key].dump();
            auto limit = std::string(key) == "turnsUsed"    ? "turnLimit"
                         : std::string(key) == "tokensUsed" ? "tokenBudget"
                                                            : "timeBudget";
            if (g.contains(limit) && g[limit].is_number())
                metrics += " / " + g[limit].dump();
            metrics += " " + std::string(name);
        }
        if (!remaining.empty())
            metrics += "    ·    " + remaining;
        if (!metrics.empty())
            label(current, metrics, "goal-detail");
        if (engine_ == "icarus" && g.contains("updatedAt") && status == "active" && processing_)
            label(current, "Work in progress", "goal-detail");
        if (auto note = g.value("note", ""); !note.empty())
            label(current, note)->set_selectable(false);
        auto& controls = row(current);
        if (!can_start || engine_ != "kimi")
            editor(current, controls, objective, "edit ", true);
        if (!can_start) {
            if (status == "active")
                button(controls, "Pause", "pause");
            else
                button(controls, "Resume", "resume", !processing_);
        }
        button(controls, "Clear", "clear", !processing_)->add_css_class("goal-remove");
    }
    if (!loaded)
        return;
    auto& queue = goals_state_.at("queue");
    auto& history = goals_state_.at("history");
    auto& upcoming = row(body);
    label(upcoming, "Up next  ·  " + std::to_string(queue.size()), "goal-title")->set_hexpand(true);
    if (queue.empty())
        label(body, "No goals in the queue.", "goal-detail");
    else if (can_start)
        button(upcoming, "Start next", "start", !processing_);
    int i = 0;
    for (auto& next : queue) {
        auto n = std::to_string(++i);
        auto& item = card();
        auto& heading = row(item);
        label(heading, n, "goal-badge")->set_valign(Gtk::Align::START);
        label(heading, next.get<std::string>())->set_hexpand(true);
        auto& actions = row(item);
        editor(item, actions, next.get<std::string>(), "change " + n + " ", false);
        button(actions, "Up", "move " + n + " " + std::to_string(i - 1), !processing_ && i > 1);
        button(actions, "Down", "move " + n + " " + std::to_string(i + 1),
               !processing_ && i < int(queue.size()));
        button(actions, "Remove", "remove " + n, !processing_)->add_css_class("goal-remove");
    }
    label(body, "History  ·  " + std::to_string(history.size()), "goal-title");
    i = 0;
    for (auto& item : history) {
        auto& past = card();
        auto& actions = row(past);
        label(actions, item.value("status", ""), "goal-detail")->set_hexpand(true);
        button(actions, "Queue again", "reuse " + std::to_string(++i), !processing_);
        label(past, item.value("objective", ""));
    }
}
} // namespace monkeybyte
