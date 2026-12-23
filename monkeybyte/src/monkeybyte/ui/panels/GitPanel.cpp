#include "monkeybyte/ui/panels/GitPanel.h"

#include "monkeybyte/AppServices.h"
#include "monkeybyte/ui/UiGuard.h"

namespace monkeybyte {

GitPanel::GitPanel(AppServices& services)
    : Gtk::Box(Gtk::Orientation::VERTICAL),
      services_(services),
      content_(Gtk::Orientation::VERTICAL, 4) {
    auto* header = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL);
    header->add_css_class("sidebar-header");
    auto* title = Gtk::make_managed<Gtk::Label>("SOURCE CONTROL");
    title->set_halign(Gtk::Align::START);
    header->append(*title);
    append(*header);

    content_.set_margin(8);
    status_.add_css_class("muted");
    status_.set_vexpand(true);
    status_.set_wrap(true);
    scroller_.set_vexpand(true);
    append(scroller_);
    set_status("No repository — open a workspace that contains a .git directory.");
}

void GitPanel::set_status(const Glib::ustring& text) {
    if (text.empty()) {
        scroller_.set_child(content_);
    } else {
        status_.set_text(text);
        scroller_.set_child(status_);
    }
}

void GitPanel::refresh() {
    displayed_ = {};
    try {
        const auto& workspace = services_.files.workspace();
        update(workspace.empty() ? GitService::Status{} : GitService::status(workspace, true));
    } catch (const std::exception& e) {
        set_status(Glib::ustring("Error loading git status: ") + e.what());
    }
}

void GitPanel::update(const GitService::Status& st) {
    if (st.is_repo && displayed_ == st) return;
    displayed_ = st;
    while (auto* child = content_.get_first_child())
        content_.remove(*child);

    if (!st.is_repo) {
        set_status("No repository — open a workspace that contains a .git directory.");
        return;
    }

    auto label = [this](const std::string& text, const char* style) {
        auto* row = Gtk::make_managed<Gtk::Label>();
        row->set_text(Glib::ustring(text).make_valid());
        row->set_xalign(0);
        row->set_ellipsize(Pango::EllipsizeMode::MIDDLE);
        row->set_tooltip_text(row->get_text());
        row->add_css_class(style);
        content_.append(*row);
    };
    label((st.detached ? "Detached HEAD · " : "Current · ") + st.branch, "heading");
    if (!st.upstream.empty()) label("Tracking " + st.upstream, "muted");

    if (!st.branches_loaded) {
        label("Could not load branches", "muted");
    } else {
        label("Local branches", "heading");
        if (st.local_branches.empty()) label("No commits yet", "muted");
        for (const auto& name : st.local_branches) {
            const bool current = !st.detached && name == st.branch;
            label((current ? "✓ " : "    ") + name, current ? "accent" : "monospace");
        }
        label("Remote branches", "heading");
        if (st.remote_branches.empty()) label("No remote branches fetched", "muted");
        for (const auto& name : st.remote_branches)
            label("    " + name, "monospace");
    }

    label("Changes", "heading");
    if (st.changes.empty()) {
        auto* clean = Gtk::make_managed<Gtk::Label>("No changes detected");
        clean->set_halign(Gtk::Align::START);
        clean->add_css_class("muted");
        content_.append(*clean);
    } else {
        for (const auto& c : st.changes) {
            auto* row = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 8);
            auto* letter = Gtk::make_managed<Gtk::Label>(std::string(1, c.status));
            letter->add_css_class("monospace");
            auto* path = Gtk::make_managed<Gtk::Label>(c.path);
            path->set_halign(Gtk::Align::START);
            path->set_ellipsize(Pango::EllipsizeMode::MIDDLE);
            row->append(*letter);
            row->append(*path);

            // porcelain paths are workspace-relative; click opens the file
            const std::string abs =
                (services_.files.workspace() / c.path).string();
            row->set_tooltip_text(abs);
            auto click = Gtk::GestureClick::create();
            click->set_button(GDK_BUTTON_PRIMARY);
            click->signal_pressed().connect(
                [this, abs](int, double, double) {
                    ui_guard("open Git change", [&] { signal_open_file_.emit(abs, 0); });
                });
            row->add_controller(click);

            content_.append(*row);
        }
    }
    set_status("");
}

} // namespace monkeybyte
