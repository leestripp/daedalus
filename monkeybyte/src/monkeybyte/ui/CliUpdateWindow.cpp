#include "monkeybyte/ui/CliUpdateWindow.h"
#include "monkeybyte/backend/SettingsStore.h"
#include "monkeybyte/ui/UiGuard.h"
#include <algorithm>
#include <thread>
#include <chrono>
#include <utility>

namespace monkeybyte {

CliUpdateWindow::CliUpdateWindow(Gtk::Window& parent, SettingsStore& store, std::function<bool()> busy)
    : store_(store), busy_(std::move(busy)) {
    set_title("CLI updates");
    set_transient_for(parent);
    set_hide_on_close(true);
    set_default_size(460, -1);
    body_.set_margin(20);
    set_child(body_);
    status_.set_xalign(0);
    status_.set_wrap(true);
    status_.add_css_class("heading");
    body_.append(status_);
    progress_.set_show_text(true);
    progress_.set_visible(false);
    body_.append(progress_);
    body_.append(rows_);
    actions_.set_halign(Gtk::Align::END);
    actions_.append(close_);
    all_.add_css_class("suggested-action");
    actions_.append(all_);
    body_.append(actions_);
    close_.signal_clicked().connect([this] { ui_guard("dismiss CLI updates", [this] { hide(); }); });
    all_.signal_clicked().connect([this] { ui_guard("update all CLIs", [this] { install("all"); }); });
    signal_close_request().connect([this] { return installing_; }, false);
}

CliUpdateWindow::~CliUpdateWindow() { alive_->store(false); pulse_.disconnect(); dismiss_.disconnect(); }

void CliUpdateWindow::check(bool manual) {
    dismiss_.disconnect();
    if (running_) {
        if (manual) {
            automatic_ = false;
            present();
        }
        return;
    }
    managing_ = false;
    automatic_ = !manual;
    tools_.clear();
    render();
    status_.set_text("Checking Codex, Kimi Code and OpenCode…");
    if (manual) present();
    work({}, manual ? "" : store_.get("cli_updates.releases").value_or(""));
}

void CliUpdateWindow::manage(std::string id) {
    dismiss_.disconnect();
    if (running_) {
        if (!installing_) pending_id_ = std::move(id);
        present();
        return;
    }
    auto tool = updates::package(id);
    if (tool.id.empty()) return;
    automatic_ = false;
    managing_ = true;
    const bool remove = !tool.path.empty();
    const bool supported = !remove || updates::can_remove(tool);
    if (!remove) {
        tool.message = "Download the latest stable release into ~/.local/bin. "
                       "You can select it after installation.";
    } else if (supported) {
        tool.message = "Remove " + tool.path + "? Settings, sign-in data and history will be kept.";
        if (store_.get("agent.engine") == id)
            tool.message += " The active agent will switch to Icarus.";
    } else {
        tool.message = tool.path + "\nUse the original package manager to remove this installation.";
    }
    tools_ = {std::move(tool)};
    render();
    status_.set_text(supported ? (remove ? "Uninstall CLI" : "Install CLI") : "Managed externally");
    close_.set_label(supported ? "Cancel" : "Close");
    all_.set_visible(supported);
    all_.set_label(remove ? "Uninstall" : "Install");
    if (remove) {
        all_.remove_css_class("suggested-action");
        all_.add_css_class("destructive-action");
    }
    close_.grab_focus();
    present();
}

void CliUpdateWindow::install(std::string id) {
    dismiss_.disconnect();
    if (running_) return;
    if (busy_()) {
        status_.set_text("Wait for the current chat activity to finish, then try again.");
        return;
    }
    automatic_ = false;
    if (managing_) {
        const auto& tool = tools_.front();
        if (!tool.path.empty() && before_remove && !before_remove(tool.id)) {
            status_.set_text("Finish your conversation before uninstalling.");
            return;
        }
        id = "manage";
        status_.set_text(tool.path.empty() ? "Downloading and verifying…" : "Uninstalling…");
    } else {
        status_.set_text("Installing updates… Keep MonkeyByte open.");
    }
    work(std::move(id), {});
}

void CliUpdateWindow::set_working(bool active) {
    pulse_.disconnect();
    running_ = active;
    if (!active) installing_ = false;
    set_modal(installing_);
    rows_.set_sensitive(!installing_);
    actions_.set_sensitive(!installing_);
    progress_.set_visible(active);
    if (!active) return;
    progress_.set_text("0 s elapsed");
    progress_.pulse();
    pulse_ = Glib::signal_timeout().connect([this, start = std::chrono::steady_clock::now()] {
        ui_guard("CLI progress", [&] {
            using namespace std::chrono;
            progress_.pulse();
            const auto seconds_elapsed = duration_cast<seconds>(steady_clock::now() - start).count();
            progress_.set_text(std::to_string(seconds_elapsed) + " s elapsed");
        });
        return running_;
    }, 100);
}

void CliUpdateWindow::work(std::string id, std::string cache) {
    installing_ = !id.empty();
    set_working(true);
    try {
        std::thread([this, alive = alive_, tools = tools_, id = std::move(id),
                     cache = std::move(cache)]() mutable {
            bool success = false, verified = true;
            ui_guard("CLI update worker", [&] {
                if (id.empty()) {
                    tools = updates::check(cache);
                } else if (id == "manage") {
                    updates::change_installation(tools.front());
                } else {
                    const auto selected = [&](const auto& tool) {
                        return tool.available() && (id == "all" || tool.id == id);
                    };
                    const auto total = std::ranges::count_if(tools, selected);
                    int index = 0;
                    for (auto& tool : tools) {
                        if (!alive->load()) return;
                        if (!selected(tool)) continue;
                        const auto suffix = tool.label + " (" + std::to_string(++index) +
                                            " of " + std::to_string(total) + ")… Keep MonkeyByte open.";
                        auto report = [this, alive, suffix](const std::string& phase) {
                            Glib::signal_idle().connect_once([this, alive, message = phase + suffix] {
                                if (alive->load() && installing_)
                                    ui_guard("CLI update status", [&] { status_.set_text(message); });
                            });
                        };
                        report("Updating ");
                        if (!updates::update(tool, [&] { report("Verifying "); })) verified = false;
                    }
                }
                success = true;
            });
            Glib::signal_idle().connect_once([this, alive, tools = std::move(tools), success, verified,
                                               cache = std::move(cache)]() mutable {
                if (!alive->load()) return;
                ui_guard("CLI update results", [&] {
                    const bool checking = !installing_;
                    set_working(false);
                    tools_ = std::move(tools);
                    render();
                    if (managing_) {
                        status_.set_text("CLI installation");
                        changed.emit();
                    }
                    if (!pending_id_.empty()) {
                        manage(std::exchange(pending_id_, {}));
                        return;
                    }
                    if (!success) {
                        status_.set_text("Couldn’t complete the update request. Try again later.");
                        return;
                    }
                    if (!checking && !managing_) {
                        if (!verified) {
                            status_.set_text("Some updates couldn’t be verified. See details below.");
                        } else if (!std::ranges::any_of(tools_, &updates::Tool::available)) {
                            status_.set_text("Updates complete. Restart MonkeyByte to use them.");
                            dismiss_ = Glib::signal_timeout().connect([this] {
                                ui_guard("close CLI updates", [this] { hide(); });
                                return false;
                            }, 3000);
                        }
                    }
                    if (checking && !updates::fresh_cache(cache))
                        store_.set("cli_updates.releases", updates::cache_versions(tools_));
                    if (automatic_ && std::ranges::any_of(tools_, &updates::Tool::available) &&
                        store_.get("cli_updates.startup").value_or("1") == "1")
                        present();
                });
            });
        }).detach();
    } catch (const std::system_error&) {
        set_working(false);
        status_.set_text("Couldn’t start the update worker.");
    }
}

void CliUpdateWindow::render() {
    while (auto* row = rows_.get_first_child()) rows_.remove(*row);
    const auto count = std::ranges::count_if(tools_, &updates::Tool::available);
    status_.set_text(count ? "CLI updates available" : "CLI versions");
    close_.set_label(count ? "Later" : "Close");
    all_.remove_css_class("destructive-action");
    all_.add_css_class("suggested-action");
    all_.set_label("Update all");
    all_.set_visible(count > 1);
    for (const auto& tool : tools_) {
        auto* row = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 12);
        auto* info = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::VERTICAL, 4);
        auto* title = Gtk::make_managed<Gtk::Label>(tool.label);
        title->set_xalign(0);
        title->add_css_class("heading");
        title->set_tooltip_text(tool.path);
        info->append(*title);
        auto text = tool.installed;
        if (tool.available()) text += " → " + tool.latest;
        if (!tool.message.empty()) text += (text.empty() ? "" : "\n") + tool.message;
        auto* detail = Gtk::make_managed<Gtk::Label>(text);
        detail->set_wrap(true);
        detail->set_xalign(0);
        info->append(*detail);
        info->set_hexpand(true);
        row->append(*info);
        if (tool.available()) {
            auto* button = Gtk::make_managed<Gtk::Button>("Update");
            button->set_valign(Gtk::Align::CENTER);
            button->set_tooltip_text("Update " + tool.label);
            button->signal_clicked().connect([this, id = tool.id] {
                ui_guard("update CLI", [&] { install(id); });
            });
            row->append(*button);
        }
        rows_.append(*row);
    }
}

} // namespace monkeybyte
