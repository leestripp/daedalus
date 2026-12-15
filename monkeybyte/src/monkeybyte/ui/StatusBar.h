#pragma once

#include "monkeybyte/backend/GitService.h"

#include <workbench/types/AgentStats.h>

#include <gtkmm.h>
#include <array>
#include <string>

namespace monkeybyte {

std::string format_context_status(const workbench::AgentStats& stats);
std::string format_git_status(const GitService::Status& status);
std::string format_git_tooltip(const GitService::Status& status);

// Bottom 24 px accent bar (design §8).
class StatusBar : public Gtk::Box {
public:
    StatusBar();
    ~StatusBar() override;
    std::string usage_text() const;

    void set_branch_info(const std::string& text); // "" hides the left label
    void set_git_info(const GitService::Status& status);
    void set_model(const std::string& model);
    // Live daedalus stats; zero stats (no session) hides the stat segments.
    void set_agent_stats(const workbench::AgentStats& stats);

private:
    void refresh_model_label();

    Gtk::Label branch_label_;
    Gtk::Label model_label_;
    Gtk::Label tokens_;
    std::array<Gtk::Label, 4> quotas_;
    sigc::connection clock_;
    void refresh_allowances();
    std::string model_;
    workbench::AgentStats stats_;
};

} // namespace monkeybyte
