// SPDX-License-Identifier: BSL-1.0
#include "monkeybyte/ui/panels/SettingsPanel.h"

#include "monkeybyte/backend/BrowserLauncher.h"
#include "monkeybyte/backend/ChatGptStatus.h"

#include <daedalus/ChatGptCredentials.h>

#include <chrono>
#include <future>
#include <utility>

namespace monkeybyte {
namespace {

std::filesystem::path chatgpt_settings_root() {
    return daedalus::SettingsStore::instance().db_path().parent_path();
}

Gtk::Label* wrapping_label(const Glib::ustring& text) {
    auto* label = Gtk::make_managed<Gtk::Label>(text);
    label->set_halign(Gtk::Align::START);
    label->set_wrap(true);
    label->set_selectable(true);
    return label;
}

} // namespace

Gtk::Widget* SettingsPanel::build_chatgpt_section() {
    auto* card = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::VERTICAL, 10);
    card->add_css_class("card");
    card->set_margin_bottom(12);

    auto* title = wrapping_label("ChatGPT plan");
    title->add_css_class("settings-section-title");
    card->append(*title);
    card->append(*wrapping_label(
        "Use your eligible ChatGPT plan through OpenAI's official sign-in. "
        "No API key or browser cookies are stored."));

    auto* actions = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 8);
    chatgpt_continue_ = Gtk::make_managed<Gtk::Button>("Continue with ChatGPT");
    chatgpt_continue_->signal_clicked().connect([this] { start_chatgpt_sign_in(); });
    actions->append(*chatgpt_continue_);
    auto* usage = Gtk::make_managed<Gtk::Button>("ChatGPT Usage");
    usage->signal_clicked().connect([this] {
        open_chatgpt_browser("https://chatgpt.com/settings/usage",
                             "ChatGPT Usage is opening in your system browser.");
    });
    actions->append(*usage);
    card->append(*actions);

    chatgpt_accounts_list_ = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::VERTICAL, 8);
    card->append(*chatgpt_accounts_list_);

    chatgpt_auth_url_ = Gtk::make_managed<Gtk::Entry>();
    chatgpt_auth_url_->set_editable(false);
    chatgpt_auth_url_->set_visible(false);
    chatgpt_auth_url_->set_hexpand(true);
    chatgpt_auth_url_->set_tooltip_text("Authorization URL for your normal system browser");
    card->append(*chatgpt_auth_url_);

    auto* browser_actions = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 8);
    auto* open = Gtk::make_managed<Gtk::Button>("Open in System Browser");
    open->signal_clicked().connect([this] {
        if (!chatgpt_auth_url_->get_text().empty()) {
            open_chatgpt_browser(chatgpt_auth_url_->get_text(),
                                 "The authorization page is opening in your system browser.");
        } else {
            chatgpt_status_->set_text("Choose Continue with ChatGPT before opening the authorization page.");
        }
    });
    browser_actions->append(*open);
    auto* copy = Gtk::make_managed<Gtk::Button>("Copy Authorization URL");
    copy->signal_clicked().connect([this] {
        if (chatgpt_auth_url_->get_text().empty()) {
            chatgpt_status_->set_text("Choose Continue with ChatGPT before copying an authorization URL.");
            return;
        }
        if (auto display = Gdk::Display::get_default()) {
            display->get_clipboard()->set_text(chatgpt_auth_url_->get_text());
            chatgpt_status_->set_text("Authorization URL copied to the clipboard.");
        } else {
            chatgpt_status_->set_text("No desktop clipboard is available; select and copy the URL field instead.");
        }
    });
    browser_actions->append(*copy);
    auto* cancel = Gtk::make_managed<Gtk::Button>("Cancel Sign-in");
    cancel->signal_clicked().connect([this] {
        if (chatgpt_flow_) chatgpt_flow_->cancel();
        chatgpt_pending_reference_.clear();
        chatgpt_auth_url_->set_visible(false);
        chatgpt_status_->set_text("ChatGPT sign-in cancelled.");
        if (chatgpt_continue_) chatgpt_continue_->set_sensitive(true);
    });
    browser_actions->append(*cancel);
    card->append(*browser_actions);

    chatgpt_callback_ = Gtk::make_managed<Gtk::Entry>();
    chatgpt_callback_->set_placeholder_text("If the callback is not detected, paste the full 127.0.0.1 callback URL here");
    chatgpt_callback_->set_hexpand(true);
    card->append(*chatgpt_callback_);
    auto* complete = Gtk::make_managed<Gtk::Button>("Complete Pasted Callback");
    complete->signal_clicked().connect([this] {
        if (!chatgpt_flow_) return;
        auto submitted = chatgpt_flow_->submit_callback(chatgpt_callback_->get_text());
        if (!submitted) chatgpt_status_->set_text(submitted.error());
        else {
            chatgpt_callback_->set_text("");
            chatgpt_status_->set_text("Validating the pasted callback and completing sign-in…");
        }
        ensure_chatgpt_timer();
    });
    card->append(*complete);

    chatgpt_status_ = wrapping_label("");
    card->append(*chatgpt_status_);
    refresh_chatgpt_accounts();
    chatgpt_status_->set_text(chatgpt::restored_connection_summary(
        daedalus::SettingsStore::instance()));
    return card;
}

void SettingsPanel::refresh_chatgpt_accounts() {
    if (!chatgpt_accounts_list_) return;
    while (auto* child = chatgpt_accounts_list_->get_first_child())
        chatgpt_accounts_list_->remove(*child);

    for (const auto& account : daedalus::ChatGptCredentials::list_accounts(chatgpt_settings_root())) {
        auto* row = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::VERTICAL, 6);
        row->add_css_class("card");
        const std::string identity = account.email.empty() ? "ChatGPT account" : account.email;
        row->append(*wrapping_label(identity + (account.connected ? "  •  Connected" : "  •  Signed out")));
        auto* buttons = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 8);
        auto* reconnect = Gtk::make_managed<Gtk::Button>(account.connected ? "Reauthorize" : "Continue with ChatGPT");
        reconnect->signal_clicked().connect([this, reference = account.reference] {
            start_chatgpt_sign_in(reference);
        });
        buttons->append(*reconnect);
        const bool syncing = chatgpt_syncing_provider_ == "chatgpt-" + account.id;
        auto* sync = Gtk::make_managed<Gtk::Button>(syncing ? "Fetching…" : "Fetch Models");
        sync->set_sensitive(account.connected && chatgpt_syncing_provider_.empty());
        sync->signal_clicked().connect([this, account] { begin_chatgpt_model_sync(account); });
        buttons->append(*sync);
        auto* sign_out = Gtk::make_managed<Gtk::Button>("Sign out");
        sign_out->set_sensitive(account.connected);
        sign_out->signal_clicked().connect([this, reference = account.reference] {
            if (chatgpt_sign_out_.valid()) return;
            chatgpt_status_->set_text("Signing out and revoking the renewable session…");
            chatgpt_sign_out_ = std::async(std::launch::async, [reference] {
                return daedalus::ChatGptCredentials::sign_out(reference);
            });
            ensure_chatgpt_timer();
        });
        buttons->append(*sign_out);
        row->append(*buttons);
        chatgpt_accounts_list_->append(*row);
    }
}

void SettingsPanel::open_chatgpt_browser(const std::string& uri,
                                         const std::string& success_message) {
    if (!chatgpt_status_) return;
    chatgpt_status_->set_text("Requesting your host system browser…");
    const std::weak_ptr<bool> alive = alive_;
    browser::launch_external(uri, [this, alive, success_message](const browser::LaunchResult& result) {
        const auto still_alive = alive.lock();
        if (!still_alive || !*still_alive || !chatgpt_status_) return;
        if (result.launched) {
            chatgpt_status_->set_text(success_message + " " + result.message);
        } else {
            chatgpt_status_->set_text("Could not open your system browser. " + result.message);
        }
    });
}

void SettingsPanel::start_chatgpt_sign_in(std::string account_reference) {
    if ((chatgpt_flow_ && chatgpt_flow_->active()) || chatgpt_model_sync_.valid() || chatgpt_sign_out_.valid()) {
        chatgpt_status_->set_text("Finish or cancel the current ChatGPT operation first.");
        return;
    }
    if (!chatgpt_flow_) chatgpt_flow_ = std::make_unique<daedalus::ChatGptOAuthFlow>();
    daedalus::ChatGptSignInRequest request;
    request.agent_name = "MonkeyByte";
    if (account_reference.empty()) {
        auto host = daedalus::ChatGptCredentials::ensure_host_id(chatgpt_settings_root());
        if (!host) { chatgpt_status_->set_text(host.error()); return; }
        request.host_id = *host;
    } else {
        auto account = daedalus::ChatGptCredentials::load_account(account_reference);
        if (!account) { chatgpt_status_->set_text(account.error()); return; }
        request.host_id = account->host_id;
        request.client_id = account->client_id;
        request.expected_subject = account->subject;
        request.login_hint = account->email;
        // Deliberately omit id_token_hint from the visible/copyable URL. The
        // hosted account selector remains available and no token is displayed.
    }
    auto url = chatgpt_flow_->start(request);
    if (!url) { chatgpt_status_->set_text(url.error()); return; }
    chatgpt_pending_reference_ = std::move(account_reference);
    chatgpt_auth_url_->set_text(*url);
    chatgpt_auth_url_->set_visible(true);
    chatgpt_continue_->set_sensitive(false);
    chatgpt_status_->set_text(
        "Complete sign-in in your normal browser. If its CAPTCHA or loopback redirect fails, "
        "copy the final 127.0.0.1 URL from the browser address bar and paste it below.");
    open_chatgpt_browser(*url,
        "The authorization page is opening in your system browser. Complete sign-in there; "
        "if its CAPTCHA or loopback redirect fails, paste the final 127.0.0.1 callback URL below.");
    ensure_chatgpt_timer();
}

void SettingsPanel::begin_chatgpt_model_sync(const daedalus::ChatGptAccount& account) {
    const std::string provider_name = "chatgpt-" + account.id;
    if (chatgpt_model_sync_.valid()) {
        chatgpt_status_->set_text("ChatGPT models are already being fetched. Please wait.");
        return;
    }
    if (!account.connected) {
        chatgpt_sync_result_provider_ = provider_name;
        chatgpt_sync_result_ = "Signed out — reconnect above";
        chatgpt_status_->set_text(
            "ChatGPT is signed out. Choose Continue with ChatGPT before fetching models.");
        refresh_providers();
        refresh_chatgpt_accounts();
        return;
    }

    chatgpt_syncing_provider_ = provider_name;
    chatgpt_sync_result_provider_.clear();
    chatgpt_sync_result_.clear();
    chatgpt_status_->set_text("Fetching models available to " +
        (account.email.empty() ? std::string("this ChatGPT account") : account.email) + "…");
    refresh_providers();
    refresh_chatgpt_accounts();
    chatgpt_model_sync_ = std::async(std::launch::async, [account] {
        auto store = daedalus::SettingsStore::instance();
        return daedalus::sync_chatgpt_models(store, account);
    });
    ensure_chatgpt_timer();
}

void SettingsPanel::ensure_chatgpt_timer() {
    if (chatgpt_timer_.connected()) return;
    chatgpt_timer_ = Glib::signal_timeout().connect(
        [this] { return poll_chatgpt_work(); }, 100);
}

bool SettingsPanel::poll_chatgpt_work() {
    if (chatgpt_flow_) {
        if (auto result = chatgpt_flow_->take_result()) {
            chatgpt_continue_->set_sensitive(true);
            if (result->tokens) {
                auto account = [this, &result]() -> std::expected<daedalus::ChatGptAccount, std::string> {
                    if (chatgpt_pending_reference_.empty()) {
                        auto host = daedalus::ChatGptCredentials::ensure_host_id(chatgpt_settings_root());
                        if (!host) return std::unexpected(host.error());
                        return daedalus::ChatGptCredentials::create_account(
                            chatgpt_settings_root(), *result->tokens, *host);
                    }
                    auto saved = daedalus::ChatGptCredentials::save_tokens(
                        chatgpt_pending_reference_, *result->tokens);
                    if (!saved) return std::unexpected(saved.error());
                    return daedalus::ChatGptCredentials::load_account(chatgpt_pending_reference_);
                }();
                if (account) {
                    auto provider = daedalus::upsert_chatgpt_provider(
                        daedalus::SettingsStore::instance(), *account);
                    if (provider) {
                        chatgpt_status_->set_text("ChatGPT account verified. Discovering account models…");
                        begin_chatgpt_model_sync(*account);
                    } else chatgpt_status_->set_text(provider.error());
                } else chatgpt_status_->set_text(account.error());
            } else chatgpt_status_->set_text(result->error);
            chatgpt_pending_reference_.clear();
            chatgpt_auth_url_->set_visible(false);
            refresh_chatgpt_accounts();
            refresh_providers();
        }
    }
    if (chatgpt_model_sync_.valid() &&
        chatgpt_model_sync_.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        auto result = chatgpt_model_sync_.get();
        chatgpt_sync_result_provider_ = std::exchange(chatgpt_syncing_provider_, {});
        if (result.success) {
            const auto count = result.model_names.size();
            chatgpt_sync_result_ = std::to_string(count) +
                (count == 1 ? " model saved" : " models saved");
            chatgpt_status_->set_text("ChatGPT connected. Fetched " + std::to_string(count) +
                " account model(s). Select one in Models.");
        } else {
            chatgpt_sync_result_ = "Fetch failed — see ChatGPT status above";
            chatgpt_status_->set_text("ChatGPT model fetch failed: " + result.error);
        }
        refresh_models();
        refresh_providers();
        refresh_chatgpt_accounts();
    }
    if (chatgpt_sign_out_.valid() &&
        chatgpt_sign_out_.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        auto result = chatgpt_sign_out_.get();
        if (!result) chatgpt_status_->set_text(result.error());
        else if (!result->empty()) chatgpt_status_->set_text(*result);
        else chatgpt_status_->set_text("Signed out. The account/client mapping is retained for reconnecting.");
        refresh_chatgpt_accounts();
        refresh_providers();
    }
    const bool busy = (chatgpt_flow_ && chatgpt_flow_->active()) ||
        chatgpt_model_sync_.valid() || chatgpt_sign_out_.valid();
    return busy;
}

} // namespace monkeybyte
