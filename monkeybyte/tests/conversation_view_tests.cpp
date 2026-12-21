#include "monkeybyte/ui/chat/ConversationView.h"

#include <chrono>
#include <iostream>
#include <memory>
#include <thread>

namespace {

int failures = 0;

void check(bool condition, const std::string& description) {
    if (condition) {
        std::cout << "  ok: " << description << '\n';
    } else {
        std::cout << "FAIL: " << description << '\n';
        ++failures;
    }
}

void pump(int milliseconds = 120) {
    auto* context = g_main_context_default();
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(milliseconds);
    while (std::chrono::steady_clock::now() < deadline) {
        // One dispatch per wall-clock slice: draining every pending source can
        // spin forever while frame-clock/spinner callbacks keep arriving.
        g_main_context_iteration(context, FALSE);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

std::string visible_label_text(Gtk::Widget& root,
                               const std::string& needle) {
    if (auto* label = dynamic_cast<Gtk::Label*>(&root)) {
        const auto text = label->get_text();
        if (label->get_mapped() && text.find(needle) != std::string::npos)
            return text;
    }
    for (auto* child = root.get_first_child(); child;
         child = child->get_next_sibling()) {
        const auto text = visible_label_text(*child, needle);
        if (!text.empty()) return text;
    }
    return {};
}

Gtk::Label* visible_label(Gtk::Widget& root, const std::string& needle) {
    if (auto* label = dynamic_cast<Gtk::Label*>(&root)) {
        if (label->get_mapped() &&
            label->get_text().find(needle) != std::string::npos)
            return label;
    }
    for (auto* child = root.get_first_child(); child;
         child = child->get_next_sibling()) {
        if (auto* found = visible_label(*child, needle)) return found;
    }
    return nullptr;
}

template<class T>
T* mapped_widget(Gtk::Widget& parent, const std::string& label = {}) {
    if (auto* widget = dynamic_cast<T*>(&parent); widget && widget->get_mapped()) {
        if constexpr (std::is_same_v<T,Gtk::Button>) {
            if (widget->get_label() == label) return widget;
        } else return widget;
    }
    for (auto* child = parent.get_first_child(); child; child = child->get_next_sibling())
        if (auto* match = mapped_widget<T>(*child,label)) return match;
    return nullptr;
}

void test_chat_player(monkeybyte::ConversationModel& model, monkeybyte::ConversationView& view) {
    // Silent test source. No audio device, external account or display service.
    auto* encoder = g_find_program_in_path("ffmpeg");
    if (!encoder) return;
    g_free(encoder);
    auto* dir = g_dir_make_tmp("mb-chat-player-XXXXXX",nullptr);
    if (!dir) { check(false,"create media test workspace"); return; }
    const std::filesystem::path root(dir);
    g_free(dir);
    const auto clip = root / "first.webm";
    std::string command = "ffmpeg -loglevel error -f lavfi -i color=c=blue:s=160x90 -t 4 -c:v libvpx ";
    auto* quoted = g_shell_quote(clip.c_str());
    command += quoted;
    g_free(quoted);
    int status = -1;
    if (!g_spawn_command_line_sync(command.c_str(),nullptr,nullptr,&status,nullptr) || status != 0) {
        std::filesystem::remove_all(root);
        return;
    }
    std::filesystem::copy_file(clip,root / "second.webm");
    model.set_workspace(root);
    model.append_assistant("[First](first.webm)");
    model.append_assistant("[Second](second.webm)");
    pump();
    auto* play = mapped_widget<Gtk::Button>(view,"Play video");
    check(play && !mapped_widget<Gtk::Video>(view),"video previews allocate no active player");
    if (play) play->activate();
    pump(900);
    auto* video = mapped_widget<Gtk::Video>(view);
    auto stream = video ? video->get_media_stream() : nullptr;
    check(stream && stream->is_prepared() && stream->get_playing(),
          "first video has a prepared playing stream");
    play = mapped_widget<Gtk::Button>(view,"Play video");
    if (play) play->activate();
    pump(900);
    auto* second = mapped_widget<Gtk::Video>(view);
    auto* still = mapped_widget<Gtk::Picture>(view);
    check(second && second == video && second->get_media_stream() == stream &&
          still && still->get_paintable() && still->get_paintable() != stream,
          "switching clips moves the same player and leaves a still");
    model.clear();
    pump();
    check(stream && !stream->get_playing() && !mapped_widget<Gtk::Video>(view),
          "clearing the transcript releases playback");
    std::filesystem::remove_all(root);
}

void run(Gtk::Application& app, Gtk::Window& window, Gtk::Box& root,
         monkeybyte::ConversationModel& model,
         monkeybyte::ConversationView& view, Gtk::Label& activity,
         Gtk::Box& composer) {
    using namespace std::chrono;
    std::vector<workbench::HistoryEntry> history;
    for (int i = 0; i < 3000; ++i) {
        const bool user = i % 2 == 0;
        history.push_back({user ? "user" : "assistant",
                           "message-" + std::to_string(i),
                           user ? "user:test" : "", "now"});
    }
    const auto before = steady_clock::now();
    model.replace_history(history);
    const auto replace_ms = duration_cast<milliseconds>(
        steady_clock::now() - before).count();
    check(replace_ms < 500,
          "3,000-message projection stays below the 500 ms budget");
    view.restore_latest();
    pump(300);

    const auto bound = view.bound_row_count();
    check(bound > 0 && bound < 64,
          "virtualized view binds only visible/near-visible rows");
    check(!visible_label_text(root, "message-2999").empty(),
          "history restore opens on the latest row");
    check(view.following(),
          "history restore leaves the follow controller at the tail");

    const auto transcript = view.scroller().compute_bounds(root);
    const auto activity_bounds = activity.compute_bounds(root);
    const auto composer_bounds = composer.compute_bounds(root);
    check(transcript && activity_bounds && composer_bounds &&
              transcript->get_height() > 100 &&
              transcript->get_y() + transcript->get_height() <=
                  activity_bounds->get_y() + 1 &&
              activity_bounds->get_y() + activity_bounds->get_height() <=
                  composer_bounds->get_y() + 1,
          "transcript, activity and composer occupy non-overlapping regions");

    view.scroller().get_vadjustment()->set_value(0.0);
    pump();
    check(!view.following(), "manual scroll away disables tail following");
    model.append_info("new notice while reading history");
    pump();
    const auto reading_value = view.scroller().get_vadjustment()->get_value();
    check(reading_value < 20.0,
          "new content does not yank a user who is reading history");
    check(view.list_view().get_first_child() != nullptr,
          "reading-history viewport keeps rows bound");

    view.jump_to_latest();
    pump();
    check(view.following() &&
              !visible_label_text(root, "new notice while reading history").empty(),
          "Jump to latest returns to the tail");

    const std::string long_user = "own submission line 1\nline 2\nline 3\n"
                                  "line 4\nline 5\nline 6\nown submission end";
    model.append_user(long_user, "user:test");
    view.jump_to_latest();
    pump(180);
    if (auto* label = visible_label(root, "own submission end")) {
        const auto label_bounds = label->compute_bounds(root);
        const auto view_bounds = view.scroller().compute_bounds(root);
        check(label_bounds && view_bounds &&
                  label_bounds->get_y() >= view_bounds->get_y() - 1 &&
                  label_bounds->get_y() + label_bounds->get_height() <=
                      view_bounds->get_y() + view_bounds->get_height() + 1,
              "Send reveals the complete multiline user row");
    } else {
        check(false, "Send reveals the complete multiline user row");
    }

    model.append_assistant_delta("stream begins");
    view.follow_tail();
    pump(50);
    model.append_assistant_delta(" and finishes fully");
    pump(100);
    check(!visible_label_text(root, "stream begins and finishes fully").empty(),
          "streaming updates reveal the complete assistant row");

    monkeybyte::ToolInfo tool;
    tool.id = "gtk-tool";
    tool.name = "execute_bash";
    tool.args = "printf gtk-test";
    tool.status = "running";
    model.append_tool(tool);
    view.follow_tail();
    pump();
    check(!visible_label_text(root, "execute_bash").empty(),
          "tool card appears at the tail");
    tool.done = true;
    tool.success = true;
    tool.status = "done (1ms)";
    tool.result = "gtk-test";
    model.update_tool(tool);
    pump();
    check(!visible_label_text(root, "execute_bash").empty(),
          "tool completion updates the same visible card");

    view.scroller().get_vadjustment()->set_value(0.0);
    pump(220);
    check(!visible_label_text(root, "message-0").empty(),
          "the complete older history remains reachable");
    check(view.bound_row_count() < 64,
          "row count stays bounded after scrolling through 3,000 items");

    view.reset_for_workspace();
    model.clear();
    pump();
    check(!visible_label_text(root, "Welcome to MonkeyByte").empty(),
          "workspace reset renders the empty welcome state");

    test_chat_player(model,view);
    window.close();
    app.quit();
}

} // namespace

int main(int argc, char* argv[]) {
    auto app = Gtk::Application::create("io.github.monkeybyte.ConversationViewTest");
    app->signal_activate().connect([app] {
        auto* window = Gtk::make_managed<Gtk::Window>();
        app->add_window(*window);
        window->set_default_size(520, 700);
        window->set_title("ConversationView test");

        auto* root = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::VERTICAL);
        auto* header = Gtk::make_managed<Gtk::Label>("Agent");
        header->set_size_request(-1, 28);
        root->append(*header);

        auto* error = Gtk::make_managed<Gtk::Label>();
        error->set_visible(false);
        root->append(*error);

        auto model = std::make_shared<monkeybyte::ConversationModel>();
        auto* view = Gtk::make_managed<monkeybyte::ConversationView>(*model);
        root->append(*view);

        auto* activity = Gtk::make_managed<Gtk::Label>("Ready");
        activity->set_name("agent-activity");
        activity->set_size_request(-1, 22);
        root->append(*activity);

        auto* composer = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL);
        composer->set_name("agent-composer");
        composer->set_size_request(-1, 44);
        composer->append(*Gtk::make_managed<Gtk::Label>("Composer"));
        root->append(*composer);

        window->set_child(*root);
        window->present();
        Glib::signal_idle().connect_once(
            [app, window, root, model, view, activity, composer] {
                run(*app, *window, *root, *model, *view, *activity, *composer);
            });
    });

    const int status = app->run(argc, argv);
    return status == 0 && failures == 0 ? 0 : 1;
}
