#include "monkeybyte/ui/chat/ConversationView.h"

#include "monkeybyte/backend/Wav.h"
#include <chrono>
#include <fstream>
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
            if (widget->get_label() == label || widget->get_tooltip_text() == label) return widget;
        } else return widget;
    }
    for (auto* child = parent.get_first_child(); child; child = child->get_next_sibling())
        if (auto* match = mapped_widget<T>(*child,label)) return match;
    return nullptr;
}

void test_sandbox_screenshot(monkeybyte::ConversationModel& model, monkeybyte::ConversationView& view) {
    namespace fs = std::filesystem;
    namespace media = monkeybyte::media;
    auto* temp = g_dir_make_tmp("mb-screenshot-XXXXXX", nullptr);
    if (!temp) { check(false, "create shared media directory"); return; }
    const fs::path dir(temp);
    g_free(temp);
    const auto workspace = dir / "workspace";
    fs::create_directory(workspace);
    const auto image = dir / "SlateApe Colour.png";
    auto pixels = Gdk::Pixbuf::create(Gdk::Colorspace::RGB, false, 8, 1920, 1080);
    pixels->fill(0x197581ff);
    pixels->save(image.string(), "png");
    const auto uri = "sandbox:" + dir.string() + "/SlateApe%20Colour.png";
    const auto text = "![SlateApe Colour page](" + uri +
                      ")\n\n[View full-resolution screenshot (1920 × 1080)](" + uri + ")";
    media::Seen seen;
    const auto refs = media::references(workspace, text, seen);
    check(refs.size() == 2 && refs.front().file.path == image && !refs.front().duplicate &&
          refs.back().duplicate && !media::resolve(workspace, image.string()),
          "explicit sandbox image links decode once without broadening ordinary paths");
    model.clear();
    model.set_workspace(workspace);
    model.append_assistant_delta(text.substr(0, 30));
    model.append_assistant_delta(text.substr(30));
    model.finalize_active_assistant();
    pump(250);
    auto* picture = mapped_widget<Gtk::Picture>(view);
    check(picture && picture->get_paintable() && picture->get_paintable()->get_intrinsic_width() == 1920 &&
          mapped_widget<Gtk::Button>(view, image.string()),
          "streamed sandbox screenshot renders inline with a full-resolution action");
    model.clear();
    model.replace_history(std::vector<workbench::HistoryEntry>{
        {"assistant", "Before image\n\n" + text + "\n\nAfter image", "codex", "now"}});
    pump(250);
    check(mapped_widget<Gtk::Picture>(view) && mapped_widget<Gtk::Button>(view, image.string()),
          "replayed sandbox Markdown restores the preview and action");
    auto* before = visible_label(view, "Before image");
    auto* after = visible_label(view, "After image");
    check(before && after && before->get_parent()->has_css_class("media-prose") &&
          after->get_parent()->has_css_class("media-prose"),
          "history keeps text before and after a preview inside padded sections");
    model.clear();
    model.replace_history(std::vector<workbench::HistoryEntry>{
        {"user", "First paragraph\n\nSecond paragraph", "user", ""},
        {"assistant", "Ordinary reply", "codex", ""}});
    pump(200);
    auto* reply = visible_label(view, "Ordinary reply");
    check(visible_label(view, "First paragraph\n\nSecond paragraph") &&
          reply && !reply->get_parent()->has_css_class("has-media") &&
          !mapped_widget<Gtk::Picture>(view),
          "next history retains paragraph spacing and resets media bubble styling");
    model.clear();
    fs::remove(image);
    pixels->save((dir / "replacement.png").string(), "png");
    fs::create_symlink(dir / "replacement.png", image);
    check(!refs.empty() && !media::valid(workspace, refs.front().file),
          "revalidate the displayed path before opening a replaced screenshot");
    const auto wav = monkeybyte::make_wav_16k_mono(std::vector<float>(16000));
    std::ofstream(dir / "sound.wav", std::ios::binary)
        .write(reinterpret_cast<const char*>(wav.data()), wav.size());
    const auto audio = media::references(workspace, "[Audio](sandbox:" + dir.string() + "/sound.wav)", seen);
    check(audio.size() == 1 && audio.front().file.kind == media::Kind::Audio &&
          media::valid(workspace, audio.front().file), "shared media also supports audio");
    check(media::references(workspace, "![remote](sandbox://example.com" + uri.substr(8) + ")", seen).empty() &&
          media::references(workspace, "![missing](sandbox:" + dir.string() + "/missing.png)", seen).empty(),
          "sandbox references require a local file");
    fs::remove_all(dir);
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
    quoted = g_shell_quote((root / "second.webm").c_str());
    command += " -t 2 -c:v libvpx ";
    command += quoted;
    g_free(quoted);
    int status = -1;
    if (!g_spawn_command_line_sync(command.c_str(),nullptr,nullptr,&status,nullptr) || status != 0) {
        std::filesystem::remove_all(root);
        return;
    }
    model.set_workspace(root);
    auto image = Gdk::Pixbuf::create(Gdk::Colorspace::RGB, false, 8, 1000, 800);
    image->fill(0x197581ff);
    image->save((root / "picture.png").string(), "png");
    model.append_assistant("![Picture](picture.png)");
    pump(200);
    auto* picture = mapped_widget<Gtk::Picture>(view);
    check(picture && picture->get_width() >= view.get_width() - 60 &&
          std::abs(picture->get_height() - picture->get_width() * .8) <= 2,
          "image grows past 240px and follows transcript width at its own aspect ratio");
    model.clear();
    auto wav = monkeybyte::make_wav_16k_mono(std::vector<float>(32000));
    std::ofstream(root / "sound.wav", std::ios::binary)
        .write(reinterpret_cast<const char*>(wav.data()), wav.size());
    model.append_assistant("[Recording](sound.wav)");
    pump(500);
    auto* audio = mapped_widget<Gtk::MediaControls>(view);
    check(audio && audio->get_media_stream() && !audio->get_media_stream()->get_playing() &&
          audio->get_media_stream()->get_duration() == 2000000 &&
          !std::dynamic_pointer_cast<Gtk::MediaFile>(audio->get_media_stream()),
          "audio shows native controls and duration before any file player exists");
    model.clear();
    model.append_assistant("[First](first.webm)");
    model.append_assistant("[Second](second.webm)");
    pump(750);
    auto* play = mapped_widget<Gtk::Button>(view,"Play video");
    auto* first = mapped_widget<Gtk::MediaControls>(view);
    auto* poster = mapped_widget<Gtk::Picture>(view);
    check(play && poster && poster->get_paintable() && poster->get_width() >= view.get_width()-60 &&
          std::abs(poster->get_height() - poster->get_width() * 9.0/16) <= 2 &&
          first && !std::dynamic_pointer_cast<Gtk::MediaFile>(first->get_media_stream()),
          "videos have full-width first frames, play overlays and controls before playback");
    if (play) play->activate();
    pump(900);
    auto stream = first ? std::dynamic_pointer_cast<Gtk::MediaFile>(first->get_media_stream()) : nullptr;
    check(stream && stream->is_prepared() && stream->get_playing() &&
          poster && poster->get_paintable() == stream, "overlay starts the video inline");
    auto click_video = [poster] {
        if (!poster) return;
        auto* controllers = gtk_widget_observe_controllers(GTK_WIDGET(poster->gobj()));
        for (guint i = 0; i < g_list_model_get_n_items(controllers); ++i) {
            auto* controller = g_list_model_get_item(controllers, i);
            if (GTK_IS_GESTURE_CLICK(controller))
                g_signal_emit_by_name(controller, "released", 1, 10.0, 10.0);
            g_object_unref(controller);
        }
        g_object_unref(controllers);
        pump();
    };
    click_video();
    check(stream && !stream->get_playing(), "click video to pause");
    click_video();
    check(stream && stream->get_playing(), "click video to resume");
    if (stream) stream->seek(3700000);
    for (int i = 0; stream && !stream->get_ended() && i < 30; ++i) pump(100);
    check(stream && stream->get_ended(), "video reaches the end");
    click_video();
    pump(300);
    check(stream && stream->get_playing() && !stream->get_ended() &&
          stream->get_timestamp() < 1500000, "click ended video to replay from the start");
    play = mapped_widget<Gtk::Button>(view,"Play video");
    auto* second = play ? mapped_widget<Gtk::MediaControls>(*play->get_parent()->get_parent()) : nullptr;
    check(stream && stream->get_volume() == 1.0, "video starts at full volume");
    if (second) {
        second->get_media_stream()->set_volume(0.5);
        second->get_media_stream()->play();
    }
    pump(800);
    auto next = second ? std::dynamic_pointer_cast<Gtk::MediaFile>(second->get_media_stream()) : nullptr;
    check(next && next->get_volume() == 0.5 && !next->get_muted(),
          "starting another clip respects its lower slider setting");
    check(stream && next && first && second != first && !stream->get_playing() &&
          !stream->get_file() && next->get_playing() && next->get_duration() == 2000000 &&
          first->get_media_stream() != stream &&
          poster && poster->get_paintable() && poster->get_paintable() != stream,
          "native play switches clips with the new duration and leaves the previous controls and still");
    model.clear();
    pump();
    check(next && !next->get_playing() && !mapped_widget<Gtk::MediaControls>(view),
          "clearing the transcript releases playback");
    model.append_assistant("[First](first.webm)");
    pump(15);
    model.clear();
    pump(300);
    check(!mapped_widget<Gtk::Picture>(view), "late poster cannot change a recycled row");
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

    const std::string table = "## Formats\n\n| Name | Notes | Count |\n"
                              "|:---|:---:|---:|\n| **PNG** | Lossless | 42 |\n\nAfter table";
    model.append_assistant_delta(table);
    pump();
    check(!visible_label_text(view, "Lossless").empty(), "streaming shows table content");
    model.finalize_active_assistant();
    pump(250);
    auto* count = visible_label(view, "42");
    auto* grid = count ? dynamic_cast<Gtk::Grid*>(count->get_parent()) : nullptr;
    check(grid && grid->has_css_class("chat-table") && count->get_xalign() == 1.f &&
          grid->get_child_at(2, 1) == count && grid->get_height() > 0 &&
          !visible_label_text(view, "After table").empty(),
          "completed table has right-aligned count and keeps surrounding text");
    model.replace_history(std::vector<workbench::HistoryEntry>{{"assistant",table,{}, {}}});
    pump(200);
    check(mapped_widget<Gtk::Grid>(view) && visible_label(view, "Lossless"),
          "history renders native table cells");
    model.clear();
    pump();
    check(!visible_label(view, "Lossless"), "clearing chat releases the table");
    model.append_assistant("```python\nif x < 10:\n    print(x)\n```");
    pump(200);
    auto* copy = mapped_widget<Gtk::Button>(view, "Copy code");
    auto* source = visible_label(view, "print(x)");
    check(copy && source && source->has_css_class("code-body") &&
          source->get_text() == "if x < 10:\n    print(x)" && visible_label(view, "python"),
          "standalone fence gets a language header, literal code and copy button");
    if (copy) copy->activate();
    pump(350);
    check(visible_label(view, "Copied"), "copy button confirms the action");
    model.clear(); // Recycle while the confirmation timeout is pending.
    model.append_assistant("Use `print(x)` here.");
    pump();
    check(!mapped_widget<Gtk::Button>(view, "Copy code"), "inline code stays in the sentence");
    model.clear();
    test_sandbox_screenshot(model, view);
    test_chat_player(model,view);
    window.close();
    app.quit();
}

} // namespace

int main(int argc, char* argv[]) {
    auto app = Gtk::Application::create("io.github.monkeybyte.ConversationViewTest",
                                        Gio::Application::Flags::NON_UNIQUE);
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
