#include "monkeybyte/ui/StatusBar.h"

#include "monkeybyte/ui/UiGuard.h"
#include <cmath>
#include <cstdio>
#include <format>
#include <ctime>

namespace monkeybyte {

namespace {

// 950 → "950", 12800 → "12.8k", 250000 → "250k"
std::string kformat(int n) {
    char buf[32];
    if (n < 1000) {
        std::snprintf(buf, sizeof(buf), "%d", n);
    } else if (n < 10000) {
        std::snprintf(buf, sizeof(buf), "%.1fk", n / 1000.0);
    } else {
        std::snprintf(buf, sizeof(buf), "%dk", n / 1000 + (n % 1000 >= 500));
    }
    return buf;
}

std::string change_count(std::size_t count) {
    return std::to_string(count) + (count == 1 ? " change" : " changes");
}

std::string commit_count(unsigned int count) {
    return std::to_string(count) + (count == 1 ? " commit" : " commits");
}

} // namespace

std::string format_cache_status(const workbench::AgentStats& stats) {
    using Status = workbench::AgentStats::CacheStatus;
    if (stats.cache_status == Status::Unavailable) return "cached —";
    if (stats.cache_status == Status::HitOnly && stats.cached_tokens <= 0) return {};
    std::string text = "cached " + kformat(stats.cached_tokens) + "/" + kformat(stats.prompt_tokens);
    if (stats.cache_status == Status::Reported && stats.prompt_tokens > 0) {
        const int pct = static_cast<int>(100.0 * stats.cached_tokens / stats.prompt_tokens + 0.5);
        text += " (" + std::to_string(pct) + "%)";
    }
    return text;
}

std::string format_git_status(const GitService::Status& status) {
    std::string text = status.branch;
    if (status.upstream.empty()) {
        text += " · no upstream";
    } else {
        text += " · " + status.upstream;
        if (status.divergence_valid) {
            if (status.behind > 0)
                text += " · ↓" + std::to_string(status.behind);
            if (status.ahead > 0)
                text += " · ↑" + std::to_string(status.ahead);
            if (status.ahead == 0 && status.behind == 0)
                text += " · up to date";
        }
    }
    if (!status.changes.empty())
        text += " · " + change_count(status.changes.size());
    return text;
}

std::string format_git_tooltip(const GitService::Status& status) {
    std::string text = "Branch: " + status.branch;
    if (status.upstream.empty()) {
        text += "\nNo upstream remote-tracking branch is configured.";
    } else {
        text += "\nUpstream: " + status.upstream;
        if (status.divergence_valid) {
            text += "\nRemote ahead: " + commit_count(status.behind) +
                    " (incoming)";
            text += "\nLocal ahead: " + commit_count(status.ahead) +
                    " (outgoing)";
        } else {
            text += "\nIncoming/outgoing comparison is unavailable.";
        }
    }
    text += "\nWorking tree: " + change_count(status.changes.size());
    return text;
}

StatusBar::StatusBar() : Gtk::Box(Gtk::Orientation::HORIZONTAL) {
    add_css_class("status-bar");
    set_size_request(-1, 24);

    branch_label_.set_halign(Gtk::Align::START);
    branch_label_.set_hexpand(true);
    branch_label_.set_ellipsize(Pango::EllipsizeMode::END);
    branch_label_.set_visible(false);
    model_label_.set_halign(Gtk::Align::END);

    append(branch_label_);
    model_label_.set_ellipsize(Pango::EllipsizeMode::MIDDLE);
    append(model_label_);
    tokens_.set_visible(false);
    append(tokens_);
    for (auto& label : quotas_) {
        label.set_visible(false);
        append(label);
    }
    clock_ = Glib::signal_timeout().connect_seconds([this] {
        ui_guard("quota countdown", [this] { refresh_allowances(); });
        return true;
    }, 30);
}

StatusBar::~StatusBar() {
    clock_.disconnect();
}

std::string StatusBar::usage_text() const {
    std::string text;
    if (tokens_.get_visible()) text = tokens_.get_text().raw();
    for (const auto& label : quotas_)
        if (label.get_visible()) text += label.get_text().raw();
    return text;
}

void StatusBar::refresh_allowances() {
    const auto now = std::time(nullptr);
    std::size_t index = 0;
    for (const auto& quota : stats_.allowances) {
        if (index >= quotas_.size()) break;
        if (quota.reset_epoch && quota.reset_epoch <= now) continue;
        auto& label = quotas_[index++];
        const double left = quota.remaining;
        std::string percent = left > 0 && left < 1 ? "<1" :
                              left > 99 && left < 100 ? ">99" : std::to_string(std::lround(left));
        label.set_text(" · " + quota.label + " " + percent + "%");
        label.set_css_classes({left < 20 ? "quota-low" : left <= 50 ? "quota-mid" : "quota-high"});
        auto tip = std::format("{} · {:.2f}% remaining", quota.label, left);
        if (quota.reset_epoch) {
            if (auto* date = g_date_time_new_from_unix_local(quota.reset_epoch)) {
                auto* local = g_date_time_format(date, "%a %d %b %Y, %H:%M:%S %Z");
                const auto minutes = (quota.reset_epoch - now + 59) / 60;
                tip += std::format("\nResets {}\nIn ", local);
                if (minutes >= 1440) tip += std::format("{}d ", minutes / 1440);
                if (minutes >= 60) tip += std::format("{}h ", minutes / 60 % 24);
                tip += std::format("{}m", minutes % 60);
                g_free(local);
                g_date_time_unref(date);
            }
        }
        label.set_tooltip_text(tip);
        label.set_visible(true);
    }
    while (index < quotas_.size()) quotas_[index++].set_visible(false);
}

void StatusBar::set_branch_info(const std::string& text) {
    branch_label_.set_text(text);
    branch_label_.set_tooltip_text("");
    branch_label_.set_visible(!text.empty());
}

void StatusBar::set_git_info(const GitService::Status& status) {
    branch_label_.set_text(format_git_status(status));
    branch_label_.set_tooltip_text(format_git_tooltip(status));
    branch_label_.set_visible(true);
}

void StatusBar::set_model(const std::string& model) {
    model_ = model;
    refresh_model_label();
}

void StatusBar::set_agent_stats(const workbench::AgentStats& stats) {
    stats_ = stats;
    refresh_model_label();
}

// §8 — right side: model + live agent stats. With no session (zeroed
// stats) only the model name shows.
void StatusBar::refresh_model_label() {
    std::string text = model_.empty() ? "No model" : model_;
    std::string usage, detail;
    if (stats_.response_tokens) {
        usage += " · Tokens " + kformat(*stats_.response_tokens);
        detail = "Latest response including input and output · " + std::to_string(*stats_.response_tokens);
    }
    if (stats_.cache_read) {
        usage += " · Cached " + kformat(*stats_.cache_read);
        if (!detail.empty()) detail += "\n";
        detail += "Input tokens served from cache · " + std::to_string(*stats_.cache_read);
    }
    tokens_.set_text(usage);
    tokens_.set_tooltip_text(detail);
    tokens_.set_visible(!usage.empty());
    refresh_allowances();
    if (stats_.iteration > 0 || stats_.total_tokens > 0) {
        text += " · " + kformat(stats_.total_tokens);
        if (stats_.max_context_size > 0) {
            text += "/" + kformat(stats_.max_context_size) + " ctx";
            const int pct = static_cast<int>(
                100.0 * stats_.total_tokens / stats_.max_context_size + 0.5);
            text += " (" + std::to_string(pct) + "%)";
        } else {
            text += " tok";
        }
        if (const auto cache = format_cache_status(stats_); !cache.empty())
            text += " · " + cache;
        text += " · iter " + std::to_string(stats_.iteration);
        if (stats_.completed_tool_calls > 0 || stats_.failed_tool_calls > 0) {
            text += " · tools " + std::to_string(stats_.completed_tool_calls);
            if (stats_.failed_tool_calls > 0)
                text += " +" + std::to_string(stats_.failed_tool_calls) + " failed";
        }
    }
    model_label_.set_text(text);
}

} // namespace monkeybyte
