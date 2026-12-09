#pragma once

#include <giomm/cancellable.h>
#include <gtkmm/scrolledwindow.h>

#include <filesystem>
#include <memory>
#include <string>
#include <string_view>

// VTE's supported GTK4 API is C; keep its headers out of this C++ interface.
typedef struct _VteTerminal VteTerminal;

namespace monkeybyte {

namespace detail {
struct TerminalChildState;
}

// One embedded terminal document: a VTE widget, its PTY, and one child shell.
// The widget owns no workspace files and is never persisted as a document.
class TerminalPage : public Gtk::ScrolledWindow {
public:
    explicit TerminalPage(const std::filesystem::path& working_directory,
                          std::string terminal_id = {},
                          bool agent_controllable = false);
    ~TerminalPage() override;

    TerminalPage(const TerminalPage&) = delete;
    TerminalPage& operator=(const TerminalPage&) = delete;

    bool running() const;
    int child_pid() const; // -1 until the asynchronous spawn succeeds
    const std::string& error_text() const;
    const std::string& terminal_id() const { return terminal_id_; }
    bool agent_controllable() const { return agent_controllable_; }

    // Send user-equivalent UTF-8 input to this tab's shell. Returns false
    // before startup, after a spawn failure, or after the child exits.
    bool send_input(std::string_view text);
    std::string text() const; // terminal scrollback, plain text (test/control)
    void focus_terminal();

private:
    std::string terminal_id_;
    bool agent_controllable_ = false;
    VteTerminal* terminal_ = nullptr;
    Glib::RefPtr<Gio::Cancellable> cancellable_;
    std::shared_ptr<detail::TerminalChildState> child_state_;
};

} // namespace monkeybyte
