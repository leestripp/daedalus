#pragma once
#include "monkeybyte/backend/CliUpdates.h"
#include <gtkmm.h>
#include <atomic>
#include <functional>
#include <memory>

namespace monkeybyte {
class SettingsStore;

class CliUpdateWindow : public Gtk::Window {
public:
    CliUpdateWindow(Gtk::Window& parent, SettingsStore& store, std::function<bool()> busy);
    ~CliUpdateWindow() override;
    void check(bool manual);
    void manage(std::string id);
    std::function<bool(const std::string&)> before_remove;
    sigc::signal<void()> changed;

private:
    void install(std::string id);
    void render();
    void set_working(bool active);
    void work(std::string id, std::string cache);

    SettingsStore& store_;
    std::function<bool()> busy_;
    std::shared_ptr<std::atomic_bool> alive_ = std::make_shared<std::atomic_bool>(true);
    std::vector<updates::Tool> tools_;
    std::string pending_id_;
    bool managing_ = false;
    bool running_ = false;
    bool installing_ = false;
    bool automatic_ = false;
    Gtk::Box body_{Gtk::Orientation::VERTICAL, 16};
    Gtk::Label status_;
    Gtk::ProgressBar progress_;
    sigc::connection pulse_, dismiss_;
    Gtk::Box rows_{Gtk::Orientation::VERTICAL, 12};
    Gtk::Box actions_{Gtk::Orientation::HORIZONTAL, 8};
    Gtk::Button close_{"Close"}, all_{"Update all"};
};
} // namespace monkeybyte
