#include "monkeybyte/ui/chat/ConversationView.h"
#include "monkeybyte/ui/chat/MediaPreview.h"

#include "monkeybyte/backend/Wav.h"
#include <chrono>
#include <cairo-pdf.h>
#include "monkeybyte/ui/HtmlView.h"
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

int sample_svg_frame(WebKitWebView* view) {
    auto pixel = std::make_shared<int>(-1);
    webkit_web_view_get_snapshot(view, WEBKIT_SNAPSHOT_REGION_VISIBLE, WEBKIT_SNAPSHOT_OPTIONS_NONE,
        nullptr, [](GObject* obj, GAsyncResult* result, gpointer data) {
            std::unique_ptr<std::shared_ptr<int>> value(static_cast<std::shared_ptr<int>*>(data));
            auto* frame = webkit_web_view_get_snapshot_finish(WEBKIT_WEB_VIEW(obj), result, nullptr);
            if (!frame) return;
            const int width = gdk_texture_get_width(frame), height = gdk_texture_get_height(frame);
            std::vector<guchar> pixels(width * height * 4);
            gdk_texture_download(frame, pixels.data(), width * 4);
            **value = pixels[4 * ((height / 2) * width + width / 2) + 1];
            g_object_unref(frame);
        }, new std::shared_ptr<int>(pixel));
    for (int i = 0; i < 100 && *pixel < 0; ++i) pump(10);
    return *pixel;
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
    check(mapped_widget<Gtk::Button>(view, "Open in default app") &&
          !mapped_widget<Gtk::Button>(view, "Expand image"),
          "image header offers the default app without an expand button");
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
    std::ofstream(workspace / "bad.svg") << "<html><svg/></html>";
    std::ofstream(workspace / "bad.pdf") << "ordinary text file";
    check(!media::resolve(workspace, "bad.svg") && !media::resolve(workspace, "bad.pdf"),
          "reject unrelated content with document extensions");
    std::ofstream(workspace / "figure.svg")
        << R"(<?xml version="1.0"?><!-- diagram --><svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 100"><rect width="200" height="100" fill="blue"><animate attributeName="fill" values="blue;lime;blue" dur="1s" repeatCount="indefinite"/></rect></svg>)";
    model.append_assistant("![Diagram](figure.svg)");
    pump(600);
    picture = mapped_widget<Gtk::Picture>(view);
    check(picture && picture->get_paintable() &&
          picture->get_paintable()->get_intrinsic_aspect_ratio() == 2.0 &&
          visible_label(view, "SVG") && !mapped_widget<Gtk::MediaControls>(view),
          "live SVG renders at its viewBox ratio without transport controls");
    Gtk::Window browser;
    WebKitWebView* web = nullptr;
    auto actions = Gio::SimpleActionGroup::create();
    actions->add_action_with_parameter("open-svg", Glib::VariantType("s"),
        [&](const Glib::VariantBase& arg) {
            auto path = Glib::VariantBase::cast_dynamic<Glib::Variant<Glib::ustring>>(arg).get();
            web = monkeybyte::HtmlView::create_svg_view(Glib::file_get_contents(path.raw()));
            browser.set_child(*monkeybyte::HtmlView::create_browser_adopt(web));
            browser.set_default_size(480, 320);
            browser.present();
        });
    view.insert_action_group("chat", actions);
    if (auto* button = mapped_widget<Gtk::Button>(view, "Open SVG in MonkeyByte browser"))
        button->activate();
    pump(1000);
    int low = 255, high = 0;
    for (int i = 0; web && i < 10 && high - low < 50; ++i) {
        const int green = sample_svg_frame(web);
        if (green >= 0) {
            low = std::min(low, green);
            high = std::max(high, green);
        }
        pump(120);
    }
    check(high - low >= 50, "SVG browser button opens an animating WebKit image");
    browser.hide();
    view.insert_action_group("chat", {});
    model.clear();
    auto* pdf = cairo_pdf_surface_create((dir / "report.pdf").c_str(), 400, 300);
    cairo_pdf_surface_set_metadata(pdf, CAIRO_PDF_METADATA_TITLE, "Quarterly report");
    cairo_surface_show_page(pdf);
    cairo_pdf_surface_set_size(pdf, 300, 400);
    cairo_surface_show_page(pdf);
    cairo_surface_destroy(pdf);
    model.replace_history(std::vector<workbench::HistoryEntry>{
        {"assistant", "[Report](sandbox:" + dir.string() + "/report.pdf)", "codex", "now"}});
    pump(800);
    picture = mapped_widget<Gtk::Picture>(view);
    check(picture && picture->get_paintable() &&
          picture->get_paintable()->get_intrinsic_width() > picture->get_paintable()->get_intrinsic_height() &&
          visible_label(view, "Quarterly report") && visible_label(view, "2 pages") &&
          mapped_widget<Gtk::Button>(view, "Open in default app") &&
          !mapped_widget<Gtk::MediaControls>(view),
          "history renders PDF page one with title, count and native open action");
    model.clear();
    std::ofstream(workspace / "broken.pdf") << "%PDF-1.7\ntruncated";
    model.append_assistant("[Broken](broken.pdf)");
    pump(500);
    check(visible_label(view, "preview unavailable") &&
          mapped_widget<Gtk::Button>(view, "Open in default app"),
          "failed PDF preview leaves the original accessible");
    model.clear();
    fs::remove_all(dir);
}

void test_inline_audio(const std::filesystem::path& root) {
    using namespace monkeybyte;
    if (!g_file_test("/usr/bin/mpv", G_FILE_TEST_IS_EXECUTABLE)) {
        std::cout << "  skip: MPV not installed\n";
        return;
    }
    // §ChatAudio: a tagged MP3 aborts the old GTK decoder on play. Use
    // actual MPV with a null output so tests never open the sound device.
    auto* path = g_shell_quote((root / "test.mp3").c_str());
    const std::string cmd = "ffmpeg -loglevel error -f lavfi -i anullsrc -t 3 -c:a libmp3lame " +
                            std::string(path);
    g_free(path);
    int status = -1;
    if (!g_spawn_command_line_sync(cmd.c_str(), nullptr, nullptr, &status, nullptr) || status != 0) {
        check(false, "generate MP3 for playback regression");
        return;
    }
    std::ofstream(root / "broken.wav") << "RIFF1234WAVEinvalid";
    Gtk::Window window;
    Gtk::Box cards(Gtk::Orientation::VERTICAL);
    window.set_child(cards);
    auto player = make_chat_player(AudioOutput::Null);
    auto add = [&](const std::string& name) -> Gtk::Widget& {
        auto& row = make_media_preview(root, {0, 0, name, *media::resolve(root, name), false}, player);
        cards.append(row);
        return row;
    };
    auto& mp3 = add("test.mp3");
    auto& wav = add("sound.wav");
    auto& broken = add("broken.wav");
    window.present();
    pump(350);
    auto click = [](Gtk::Widget& row, const char* label) {
        if (auto* button = mapped_widget<Gtk::Button>(row, label))
            g_signal_emit_by_name(button->gobj(), "clicked");
        else check(false, std::string("missing ") + label);
    };
    auto* timeline = mapped_widget<Gtk::Scale>(mp3);
    auto* volume = mapped_widget<Gtk::ScaleButton>(mp3);
    if (!timeline || !volume) {
        check(false, "audio controls available");
        return;
    }
    click(mp3, "Play audio");
    for (int i = 0; i < 30 && timeline->get_value() < 0.2; ++i) pump(60);
    check(timeline->get_value() >= 0.2, "MP3 playback advances safely");
    click(mp3, "Pause audio");
    pump(200);
    const auto paused = timeline->get_value();
    pump(180);
    check(paused == timeline->get_value(), "pause holds position");
    volume->set_value(0.45);
    gboolean handled = false;
    g_signal_emit_by_name(timeline->gobj(), "change-value", GTK_SCROLL_JUMP, 2.1, &handled);
    pump(150);
    check(handled && timeline->get_value() >= 2, "seek while paused");
    click(mp3, "Play audio");
    for (int i = 0; i < 40 && !mapped_widget<Gtk::Button>(mp3, "Replay audio"); ++i) pump(60);
    click(mp3, "Replay audio");
    pump(300);
    check(timeline->get_value() < 1 && volume->get_value() == 0.45,
          "replay starts from zero with the selected volume");
    click(wav, "Play audio");
    pump(300);
    check(mapped_widget<Gtk::Button>(mp3, "Play audio") &&
          mapped_widget<Gtk::Button>(wav, "Pause audio"), "switching clips resets the old row");
    click(broken, "Play audio");
    for (int i = 0; i < 30 && !visible_label(broken, "Playback unavailable"); ++i) pump(60);
    check(visible_label(broken, "Playback unavailable"), "a bad file fails in its card");
    click(wav, "Play audio");
    pump(350);
    check(mapped_widget<Gtk::Button>(wav, "Pause audio"), "another clip works after a decoder error");
    window.hide();
    pump();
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
    check(mapped_widget<Gtk::Button>(view, "Play audio") &&
          mapped_widget<Gtk::ScaleButton>(view) && visible_label(view, "0:00 / 0:02") &&
          !mapped_widget<Gtk::MediaControls>(view),
          "audio shows transport, volume and duration without creating a GTK decoder");
    model.clear();
    test_inline_audio(root);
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
