#include "monkeybyte/AppServices.h"
#include "monkeybyte/ui/EditorArea.h"
#include "monkeybyte/ui/MainWindow.h"
#include "monkeybyte/ui/TerminalPage.h"
#include "monkeybyte/ui/UiControl.h"
#include "monkeybyte/ui/WindowScreenshot.h"

#include <gtkmm/application.h>
#include <gtkmm/label.h>
#include <gtkmm/window.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <string>
#include <thread>

#include <pwd.h>
#include <signal.h>
#include <unistd.h>

namespace {

namespace fs = std::filesystem;
using namespace std::chrono_literals;

int failures = 0;

void check(bool condition, const std::string& description) {
    if (condition) {
        std::cout << "  ok: " << description << '\n';
    } else {
        std::cerr << "FAIL: " << description << '\n';
        ++failures;
    }
}

void pump(int milliseconds = 100) {
    auto* context = g_main_context_default();
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(milliseconds);
    while (std::chrono::steady_clock::now() < deadline) {
        g_main_context_iteration(context, FALSE);
        std::this_thread::sleep_for(1ms);
    }
}

bool pump_until(const std::function<bool()>& predicate,
                int timeout_ms = 8000) {
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate()) return true;
        g_main_context_iteration(g_main_context_default(), FALSE);
        std::this_thread::sleep_for(5ms);
    }
    return predicate();
}

bool contains_line(const std::string& text, const std::string& expected) {
    size_t begin = 0;
    while (begin <= text.size()) {
        const size_t end = text.find('\n', begin);
        std::string line = text.substr(
            begin, end == std::string::npos ? std::string::npos : end - begin);
        const auto first = line.find_first_not_of(" \t\r");
        const auto last = line.find_last_not_of(" \t\r");
        if (first != std::string::npos &&
            line.substr(first, last - first + 1) == expected)
            return true;
        if (end == std::string::npos) break;
        begin = end + 1;
    }
    return false;
}

bool has_label(Gtk::Widget& root, const std::string& expected) {
    if (auto* label = dynamic_cast<Gtk::Label*>(&root);
        label && label->get_text() == expected)
        return true;
    for (auto* child = root.get_first_child(); child;
         child = child->get_next_sibling())
        if (has_label(*child, expected)) return true;
    return false;
}

bool process_gone(int pid) {
    if (pid <= 0) return true;
    if (::kill(static_cast<pid_t>(pid), 0) == 0) return false;
    return errno == ESRCH;
}

void set_env(const char* name, const std::string& value) {
    ::setenv(name, value.c_str(), 1);
}

void test_terminal_approval_precheck() {
    std::cout << "Terminal approval precheck\n";
    const nlohmann::json args{{"id", "terminal-1"},
                              {"input", "printf ok\n"}};

    int checks = 0;
    int approvals = 0;
    const bool closed_denied =
        monkeybyte::MainWindow::approve_terminal_send_with_check(
            args,
            [&](const std::string& id) {
                ++checks;
                return id != "terminal-1";
            },
            [&](const std::string&) {
                ++approvals;
                return true;
            });
    check(!closed_denied && checks == 1 && approvals == 0,
          "closed terminal is rejected before Bash approval");

    checks = 0;
    approvals = 0;
    const bool open_denied =
        monkeybyte::MainWindow::approve_terminal_send_with_check(
            args,
            [&](const std::string&) {
                ++checks;
                return true;
            },
            [&](const std::string&) {
                ++approvals;
                return false;
            });
    check(!open_denied && checks == 1 && approvals == 1,
          "running terminal applies Bash approval exactly once");

    checks = 0;
    approvals = 0;
    const bool approved =
        monkeybyte::MainWindow::approve_terminal_send_with_check(
            args,
            [&](const std::string&) {
                ++checks;
                return true;
            },
            [&](const std::string&) {
                ++approvals;
                return true;
            });
    check(approved && checks == 1 && approvals == 1,
          "approved terminal input is allowed to proceed");
}

void run(Gtk::Application& app, Gtk::Window& window,
         monkeybyte::AppServices& services, monkeybyte::EditorArea& editor,
         const fs::path& workspace) {
    services.files.set_workspace(workspace);
    const std::string first_user_id = editor.open_terminal();
    const std::string second_user_id = editor.open_terminal();
    check(first_user_id == "terminal-1" && second_user_id == "terminal-2",
          "terminal tabs receive stable unique ids");
    pump(200);

    auto pages = editor.terminal_pages();
    check(pages.size() == 2, "Open Terminal creates two independent document tabs");
    check(has_label(editor, "Terminal 1") && has_label(editor, "Terminal 2"),
          "terminal tabs have stable numbered labels");
    check(editor.active_terminal_page() == (pages.size() == 2 ? pages[1] : nullptr),
          "the newest terminal tab becomes active");
    if (pages.size() != 2) {
        editor.close_all();
        window.close();
        app.quit();
        return;
    }

    auto* first = pages[0];
    auto* second = pages[1];
    check(pump_until([&] { return first->running() && second->running(); }),
          "both shells start successfully");
    check(first->child_pid() > 0 && second->child_pid() > 0 &&
              first->child_pid() != second->child_pid(),
          "terminal tabs own distinct shell processes");
    check(first->error_text().empty() && second->error_text().empty(),
          "shell startup reports no errors");
    if (!first->running() || !second->running()) {
        editor.close_all();
        window.close();
        app.quit();
        return;
    }

    const int first_pid = first->child_pid();
    const int second_pid = second->child_pid();

    // Disable terminal echo and prompts so assertions inspect command output,
    // not the echoed command strings themselves.
    check(first->send_input("stty -echo; export PS1=''\n") &&
              second->send_input("stty -echo; export PS1=''\n"),
          "both terminals accept user-equivalent input");
    pump(150);
    constexpr char first_marker[] = "MB_TERMINAL_ONE_9D4F";
    constexpr char second_marker[] = "MB_TERMINAL_TWO_71C2";
    first->send_input(std::string("printf '") + first_marker + "\\n'; pwd\n");
    second->send_input(std::string("cd /; printf '") + second_marker +
                       "\\n'; pwd\n");

    check(pump_until([&] {
              const auto one = first->text();
              const auto two = second->text();
              return one.find(first_marker) != std::string::npos &&
                     two.find(second_marker) != std::string::npos &&
                     contains_line(one, workspace.string()) &&
                     contains_line(two, "/");
          }),
          "both shells execute commands and report their working directories");

    const auto first_text = first->text();
    const auto second_text = second->text();
    check(first_text.find(first_marker) != std::string::npos &&
              contains_line(first_text, workspace.string()),
          "the first terminal starts in the workspace root");
    check(second_text.find(second_marker) != std::string::npos &&
              contains_line(second_text, "/"),
          "the second terminal executes its own cwd-changing command");
    check(first_text.find(second_marker) == std::string::npos &&
              second_text.find(first_marker) == std::string::npos,
          "input and output remain isolated between terminal tabs");
    check(!editor.save_active(), "terminal tabs have no file-save action");

    std::cout << "  active terminal allocation: " << second->get_allocated_width()
              << 'x' << second->get_allocated_height() << '\n';
    check(second->get_allocated_width() >= 700 &&
              second->get_allocated_height() >= 400,
          "the active terminal page fills the available document body");

    // Two captures are intentional: a cached-frame implementation can work
    // once and then return no render node on a later request. VTE contents
    // must participate in the same fresh GTK snapshot as ordinary widgets.
    const fs::path active_shot = workspace.parent_path() / "terminal-active.png";
    const fs::path repeat_shot = workspace.parent_path() / "terminal-repeat.png";
    const auto first_capture =
        monkeybyte::capture_window_screenshot(window, active_shot.string());
    const auto repeat_capture =
        monkeybyte::capture_window_screenshot(window, repeat_shot.string());
    check(first_capture && repeat_capture &&
              fs::file_size(active_shot) > 1000 &&
              fs::file_size(repeat_shot) > 1000,
          "repeated window screenshots capture the active terminal");

    const fs::path note = workspace / "editor-switch.txt";
    std::ofstream(note) << "terminal tab switching\n";
    editor.open_file(note.string());
    pump();
    check(editor.active_terminal_page() == nullptr,
          "a text document can activate over the terminal pages");
    editor.close_active();
    pump();
    check(editor.active_terminal_page() == second,
          "closing the text document restores the previous terminal tab");

    editor.close_active(); // second terminal
    check(pump_until([&] { return process_gone(second_pid); }),
          "closing a terminal tab hangs up and reaps its shell");
    check(editor.terminal_pages().size() == 1 &&
              editor.active_terminal_page() == first,
          "closing one terminal leaves the other terminal usable");
    check(first->running() && first->send_input("printf 'MB_STILL_RUNNING\\n'\n") &&
              pump_until([&] {
                  return first->text().find("MB_STILL_RUNNING") !=
                         std::string::npos;
              }),
          "the remaining shell still accepts and runs commands");

    editor.close_active(); // first terminal
    check(editor.terminal_pages().empty(),
          "closing the last terminal returns to the empty document state");
    check(pump_until([&] { return process_gone(first_pid); }),
          "closing the last terminal leaves no shell process behind");

    // Destroying the VTE must not invalidate subsequent window captures.
    const fs::path closed_shot = workspace.parent_path() / "terminal-closed.png";
    const auto closed_capture =
        monkeybyte::capture_window_screenshot(window, closed_shot.string());
    check(closed_capture && fs::file_size(closed_shot) > 1000,
          "window screenshots still work after the terminal closes");

    // Container/GUI environments may not export SHELL. In that case the
    // terminal must use the account login shell, not unconditionally choose
    // Dash; on Bash this also supplies normal readline Tab completion.
    ::unsetenv("SHELL");
    const passwd* account = ::getpwuid(::getuid());
    check(account && account->pw_shell && *account->pw_shell,
          "the test account has a login shell");
    editor.open_terminal();
    pump(200);
    pages = editor.terminal_pages();
    check(pages.size() == 1, "the fallback-shell terminal opens");
    if (pages.size() != 1 || !account || !account->pw_shell) {
        editor.close_all();
        window.close();
        app.quit();
        return;
    }
    auto* fallback = pages[0];
    check(pump_until([&] { return fallback->running(); }),
          "the account login shell starts when SHELL is unset");
    if (!fallback->running()) {
        editor.close_all();
        window.close();
        app.quit();
        return;
    }
    const int fallback_pid = fallback->child_pid();
    std::error_code error;
    const fs::path expected_shell = fs::canonical(account->pw_shell, error);
    const fs::path actual_shell = fs::read_symlink(
        "/proc/" + std::to_string(fallback_pid) + "/exe", error);
    check(!error && actual_shell == expected_shell,
          "an unset SHELL uses the account login shell executable");

    const fs::path completion_file = workspace / "mb-completion-target.txt";
    std::ofstream(completion_file) << "MB_TAB_COMPLETION_OK\n";
    const std::string shell_name = expected_shell.filename().string();
    if (shell_name == "bash") {
        check(fallback->send_input("cat mb-completion-tar\t\n") &&
                  pump_until([&] {
                      return fallback->text().find("MB_TAB_COMPLETION_OK") !=
                             std::string::npos;
                  }),
              "Bash completes a partial filename when VTE sends Tab");
    }

    editor.close_active();
    check(pump_until([&] { return process_gone(fallback_pid); }),
          "the fallback login shell is reaped after tab closure");

    // Ownership is an explicit property of the tab, not merely an id naming
    // convention. Guessing a user terminal's id must not grant agent access.
    const std::string user_id = editor.open_terminal(false);
    const std::string agent_id = editor.open_terminal(true);
    pump(200);
    auto* user_page = editor.terminal_page_for_id(user_id);
    auto* agent_page = editor.terminal_page_for_id(agent_id, true);
    check(user_page && !user_page->agent_controllable() &&
              agent_page && agent_page->agent_controllable() &&
              has_label(editor, "Agent Terminal " +
                                   agent_id.substr(agent_id.find('-') + 1)),
          "agent terminal ownership and its visible label are explicit");
    check(editor.terminal_page_for_id(user_id, true) == nullptr &&
              !editor.activate_terminal(user_id, true) &&
              !editor.close_terminal(user_id, true),
          "agent-only lookup, activation and close reject a user terminal");
    check(editor.terminal_page_for_id(agent_id) == agent_page &&
              editor.activate_terminal(agent_id, true) &&
              editor.active_terminal_page() == agent_page,
          "agent-only lookup and activation accept an agent terminal");
    check(pump_until([&] { return agent_page && agent_page->running(); }),
          "the agent-owned shell starts successfully");
    if (agent_page && agent_page->running()) {
        const fs::path page_shot = workspace.parent_path() / "terminal-page.png";
        const auto capture =
            monkeybyte::capture_widget_screenshot(*agent_page, page_shot.string());
        check(capture && fs::file_size(page_shot) > 1000,
              "terminal-page screenshots use the same fresh VTE snapshot path");
    }
    const int agent_pid = agent_page ? agent_page->child_pid() : -1;
    check(editor.close_terminal(agent_id, true) &&
              editor.terminal_page_for_id(agent_id, true) == nullptr &&
              pump_until([&] { return process_gone(agent_pid); }),
          "agent close removes only the agent terminal and reaps its shell");
    check(editor.active_terminal_page() == user_page,
          "a rejected agent close leaves the user terminal available");
    editor.close_active();

    // Approved commands run their approval callback on the caller worker.
    // Main-thread/D-Bus callers are denied instead of deadlocking GTK, and a
    // denial must never reach the PTY-writing handler.
    auto& control = monkeybyte::UiControl::instance();
    control.mark_main_thread();
    std::atomic<int> approval_calls = 0;
    std::atomic<int> executions = 0;
    control.register_approved_command(
        "test.approval", "test approval gate",
        [&](const nlohmann::json&) {
            ++executions;
            return nlohmann::json{{"ran", true}};
        },
        [&](const nlohmann::json&) {
            ++approval_calls;
            return false;
        });
    const auto main_thread_denial =
        control.execute("test.approval", nlohmann::json::object());
    check(main_thread_denial.value("denied", false) &&
              approval_calls == 0 && executions == 0,
          "an approved command cannot bypass its worker approval on the main thread");

    std::atomic<bool> worker_done = false;
    nlohmann::json worker_result;
    std::thread worker([&] {
        worker_result = control.execute("test.approval", nlohmann::json::object());
        worker_done = true;
    });
    check(pump_until([&] { return worker_done.load(); }),
          "a denied worker approval returns promptly");
    worker.join();
    check(worker_result.value("denied", false) && approval_calls == 1 &&
              executions == 0,
          "denial prevents the protected handler from executing");

    control.register_approved_command(
        "test.approval", "test approval gate",
        [&](const nlohmann::json&) {
            ++executions;
            return nlohmann::json{{"ran", true}};
        },
        [&](const nlohmann::json&) {
            ++approval_calls;
            return true;
        });
    worker_done = false;
    worker_result.clear();
    worker = std::thread([&] {
        worker_result = control.execute("test.approval", nlohmann::json::object());
        worker_done = true;
    });
    check(pump_until([&] { return worker_done.load(); }),
          "an approved worker command reaches its GTK handler");
    worker.join();
    check(worker_result.value("ran", false) && approval_calls == 2 &&
              executions == 1,
          "approval executes the protected handler exactly once");

    window.close();
    app.quit();
}

} // namespace

int main(int argc, char* argv[]) {
    test_terminal_approval_precheck();

    const fs::path test_root =
        fs::temp_directory_path() /
        ("monkeybyte_terminal_tests_" + std::to_string(::getpid()));
    fs::remove_all(test_root);
    const fs::path home = test_root / "home";
    const fs::path workspace = test_root / "workspace";
    fs::create_directories(workspace);

    set_env("HOME", home.string());
    set_env("XDG_DATA_HOME", (home / "data").string());
    set_env("XDG_CONFIG_HOME", (home / "config").string());
    set_env("XDG_STATE_HOME", (home / "state").string());
    set_env("XDG_CACHE_HOME", (home / "cache").string());
    set_env("DAEDALUS_HOME", (home / "daedalus").string());
    set_env("SHELL", "/bin/sh");
    set_env("ENV", "");

    auto app = Gtk::Application::create(
        "io.github.monkeybyte.TerminalTest",
        Gio::Application::Flags::NON_UNIQUE);
    std::unique_ptr<monkeybyte::AppServices> services;
    app->signal_activate().connect([&] {
        services = std::make_unique<monkeybyte::AppServices>();
        auto* window = Gtk::make_managed<Gtk::Window>();
        app->add_window(*window);
        window->set_default_size(900, 650);
        window->set_title("Embedded terminal test");
        auto* editor = Gtk::make_managed<monkeybyte::EditorArea>(*services);
        window->set_child(*editor);
        window->present();
        Glib::signal_idle().connect_once([&, window, editor] {
            run(*app, *window, *services, *editor, workspace);
        });
    });

    const int status = app->run(argc, argv);
    services.reset();
    fs::remove_all(test_root);
    return status == 0 && failures == 0 ? 0 : 1;
}
