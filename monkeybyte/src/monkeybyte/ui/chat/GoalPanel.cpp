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
    if (!processing_)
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
void AgentPanel::render_goals() {
    const bool loaded = goals_state_.is_object();
    auto g = loaded ? goals_state_.at("goal") : json(nullptr);
    const bool has = g.is_object();
    const auto status = has ? g.value("status", "") : "";
    const auto objective = has ? g.value("objective", "") : "";
    goal_strip_.set_visible(has);
    goal_strip_.set_text("Goal · " + status + " · " + objective);
    goal_strip_.set_single_line_mode(true);
    goal_strip_.set_tooltip_text(objective);
    if (!goals_window_.get_visible() && !goals_window_.get_transient_for())
        return;
    auto& body = goals_rows_;
    goals_window_.unset_focus();
    while (auto* child = body.get_first_child())
        body.remove(*child);
    auto label = [&](std::string text, const char* style = "") {
        auto* l = Gtk::make_managed<Gtk::Label>(text);
        l->set_xalign(0);
        l->set_wrap(true);
        l->set_wrap_mode(Pango::WrapMode::WORD_CHAR);
        l->set_selectable(!*style);
        if (*style)
            l->add_css_class(style);
        body.append(*l);
    };
    auto row = [&]() -> Gtk::Box& {
        auto* r = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 6);
        body.append(*r);
        return *r;
    };
    auto button = [&](Gtk::Box& r, std::string title, std::string action, bool enabled = true) {
        auto* b = Gtk::make_managed<Gtk::Button>(title);
        b->set_sensitive(enabled);
        b->signal_clicked().connect([this, action] {
            ui_guard("goal action", [&] {
                auto cmd = action;
                if (cmd.ends_with(' ')) {
                    auto text = goal_entry_.get_text().raw();
                    if (text.find_first_not_of(" \n\r\t") == text.npos) {
                        goal_error_.set_text("Enter a value in the field above.");
                        goal_entry_.grab_focus();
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
    label(has      ? "Current goal  ·  " + status
          : loaded ? "No current goal"
                   : "Refresh to load this conversation’s goals",
          "heading");
    if (has) {
        label(objective);
        std::string metrics;
        for (auto [key, name] :
             {std::pair{"turnsUsed", "turns"}, {"tokensUsed", "tokens"}, {"timeUsedSeconds", "seconds"}}) {
            if (!g.contains(key) || !g[key].is_number())
                continue;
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
        if (!metrics.empty())
            label(metrics);
        if (g.contains("note"))
            label(g.value("note", ""));
    }
    auto& controls = row();
    button(controls, "Refresh", "status", !processing_);
    if (has) {
        if (status == "active")
            button(controls, "Pause", "pause");
        else if (status != "complete")
            button(controls, "Resume", "resume", !processing_);
        button(controls, "Clear", "clear", !processing_)->add_css_class("destructive-action");
    }
    body.append(*Gtk::make_managed<Gtk::Separator>());
    label("Objective", "heading");
    body.append(goal_entry_);
    if (!has || status == "complete") {
        if (engine_ == "icarus")
            label("Optional limits before the objective, e.g. --turns 5 --tokens 50000 --seconds 600");
        if (engine_ == "codex")
            label("Optional token limit before the objective, e.g. --tokens 50000");
    }
    body.append(goal_error_);
    auto& create = row();
    if (!has || status == "complete")
        button(create, "Start goal", "create ", loaded && !processing_)->add_css_class("suggested-action");
    else {
        button(create, "Update", "edit ", !processing_);
        if (engine_ != "kimi")
            button(create, "Replace", "replace ", !processing_);
    }
    button(create, "Queue next", "next ", loaded);
    if (has && status != "complete" && engine_ != "kimi") {
        label("Enter a positive number above to set a limit.");
        auto& limits = row();
        button(limits, "Tokens", "budget ", !processing_);
        if (engine_ == "icarus") {
            button(limits, "Turns", "limit ", !processing_);
            button(limits, "Seconds", "time ", !processing_);
        }
    }
    if (!loaded)
        return;
    auto& queue = goals_state_.at("queue");
    auto& history = goals_state_.at("history");
    label("Up next  ·  " + std::to_string(queue.size()), "heading");
    if (queue.empty())
        label("Queued goals start after successful completion.");
    else if (!has || status == "complete")
        button(row(), "Start next", "start", !processing_);
    int i = 0;
    for (auto& next : queue) {
        auto n = std::to_string(++i);
        label(n + ".  " + next.get<std::string>());
        auto& actions = row();
        button(actions, "Up", "move " + n + " " + std::to_string(i - 1), !processing_ && i > 1);
        button(actions, "Down", "move " + n + " " + std::to_string(i + 1),
               !processing_ && i < int(queue.size()));
        button(actions, "Update", "change " + n + " ", !processing_);
        button(actions, "Remove", "remove " + n, !processing_);
    }
    label("History  ·  " + std::to_string(history.size()), "heading");
    i = 0;
    for (auto& item : history) {
        label(item.value("status", "") + " · " + item.value("objective", ""));
        button(row(), "Queue again", "reuse " + std::to_string(++i), !processing_);
    }
}
} // namespace monkeybyte
