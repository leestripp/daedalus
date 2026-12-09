#include "monkeybyte/ui/TerminalPage.h"

#include "monkeybyte/backend/Logger.h"

#include <gtkmm/widget.h>
#include <vte/vte.h>

#include <cstdlib>
#include <memory>
#include <string>
#include <utility>

#include <pwd.h>
#include <signal.h>
#include <unistd.h>

namespace monkeybyte {

struct detail::TerminalChildState {
    int pid = -1;
    bool exited = false;
    std::string error;
};

namespace {

std::string default_shell() {
    if (const char* shell = std::getenv("SHELL"); shell && *shell) return shell;
    // GUI/container environments often omit SHELL. Match a normal terminal's
    // account default (usually Bash) instead of silently degrading to Dash.
    if (const passwd* entry = ::getpwuid(::getuid());
        entry && entry->pw_shell && *entry->pw_shell)
        return entry->pw_shell;
    return "/bin/sh";
}

std::string printable_error(const GError* error) {
    if (!error) return "unknown error";
    std::string message = error->message;
    // GError text is not terminal-safe input. Strip control characters so an
    // unusual path or launcher error cannot inject terminal escape sequences.
    for (char& c : message) {
        if (static_cast<unsigned char>(c) < 0x20 || c == 0x7f) c = ' ';
    }
    return message;
}

void on_spawn_finished(VteTerminal* terminal, GPid pid, GError* error,
                       gpointer user_data) {
    const std::unique_ptr<std::shared_ptr<detail::TerminalChildState>> state(
        static_cast<std::shared_ptr<detail::TerminalChildState>*>(user_data));
    if (error) {
        if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
            (*state)->error = printable_error(error);
            Logger::instance().error("embedded terminal spawn failed: " +
                                     (*state)->error);
            const std::string message =
                "\r\n[Unable to start shell: " + (*state)->error + "]\r\n";
            vte_terminal_feed(terminal, message.data(),
                              static_cast<gssize>(message.size()));
            vte_terminal_set_input_enabled(terminal, FALSE);
        }
        return;
    }
    (*state)->pid = static_cast<int>(pid);
}

void on_child_exited(VteTerminal* terminal, gint, gpointer user_data) {
    auto* state = static_cast<std::shared_ptr<detail::TerminalChildState>*>(
        user_data);
    (*state)->exited = true;
    vte_terminal_set_input_enabled(terminal, FALSE);
    constexpr char message[] = "\r\n[Process exited]\r\n";
    vte_terminal_feed(terminal, message,
                      static_cast<gssize>(sizeof(message) - 1));
}

void destroy_state(gpointer data, GClosure*) {
    delete static_cast<std::shared_ptr<detail::TerminalChildState>*>(data);
}

} // namespace

TerminalPage::TerminalPage(const std::filesystem::path& working_directory,
                           std::string terminal_id,
                           bool agent_controllable)
    : terminal_id_(std::move(terminal_id)),
      agent_controllable_(agent_controllable),
      cancellable_(Gio::Cancellable::create()),
      child_state_(std::make_shared<detail::TerminalChildState>()) {
    terminal_ = VTE_TERMINAL(vte_terminal_new());
    auto* widget = Glib::wrap(GTK_WIDGET(terminal_));
    widget->set_hexpand(true);
    widget->set_vexpand(true);
    set_hexpand(true);
    set_vexpand(true);
    set_policy(Gtk::PolicyType::NEVER, Gtk::PolicyType::AUTOMATIC);
    set_child(*widget);

    vte_terminal_set_scrollback_lines(terminal_, 10000);
    vte_terminal_set_scroll_on_keystroke(terminal_, TRUE);
    vte_terminal_set_scroll_on_output(terminal_, FALSE);
    vte_terminal_set_mouse_autohide(terminal_, TRUE);

    // Both callbacks own an independent shared_ptr. A closing page can cancel
    // an in-flight spawn without leaving a callback pointing at a dead owner.
    g_signal_connect_data(
        terminal_, "child-exited", G_CALLBACK(on_child_exited),
        new std::shared_ptr<detail::TerminalChildState>(child_state_), destroy_state,
        static_cast<GConnectFlags>(0));

    std::string shell = default_shell();
    char* argv[] = {shell.data(), nullptr};
    const std::string directory = working_directory.string();
    vte_terminal_spawn_async(
        terminal_, VTE_PTY_DEFAULT, directory.c_str(), argv, nullptr,
        G_SPAWN_SEARCH_PATH, nullptr, nullptr, nullptr, -1,
        cancellable_->gobj(), on_spawn_finished,
        new std::shared_ptr<detail::TerminalChildState>(child_state_));
}

TerminalPage::~TerminalPage() {
    // Destroying the widget closes the PTY, which hangs up its foreground
    // process group. SIGHUP the shell as well so tab close is prompt even when
    // it is idle; VTE remains responsible for watching and reaping the child.
    if (running()) ::kill(static_cast<pid_t>(child_state_->pid), SIGHUP);
    cancellable_->cancel();
}

bool TerminalPage::running() const {
    return child_state_->pid > 0 && !child_state_->exited &&
           child_state_->error.empty();
}

int TerminalPage::child_pid() const {
    return child_state_->pid;
}

const std::string& TerminalPage::error_text() const {
    return child_state_->error;
}

bool TerminalPage::send_input(std::string_view text) {
    if (!running()) return false;
    vte_terminal_feed_child(terminal_, text.data(),
                            static_cast<gssize>(text.size()));
    return true;
}

std::string TerminalPage::text() const {
    gsize length = 0;
    char* contents = vte_terminal_get_text_range_format(
        terminal_, VTE_FORMAT_TEXT, 0, 0,
        vte_terminal_get_row_count(terminal_), 0, &length);
    if (!contents) return {};
    std::string result(contents, length);
    g_free(contents);
    return result;
}

void TerminalPage::focus_terminal() {
    gtk_widget_grab_focus(GTK_WIDGET(terminal_));
}

} // namespace monkeybyte
