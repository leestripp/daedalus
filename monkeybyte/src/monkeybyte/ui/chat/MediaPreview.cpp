#include "MediaPreview.h"
#include "monkeybyte/ui/UiGuard.h"

#include <gtkmm.h>
#include <algorithm>
#include <cmath>
#include <deque>
#include <functional>
#include <format>
#include <sstream>

namespace monkeybyte {
class MediaPreview;
namespace {
using media::Kind;
using Texture = Glib::RefPtr<Gdk::Texture>;

// §ChatMedia 2026-12-21. A ListView may bind many rows at once. Only one
// metadata/poster job runs per view. Unbound rows release their request and
// never receive a late reply. These probes neither play nor reserve audio.
struct Probe {
    std::filesystem::path workspace;
    media::File file;
    bool poster;
    std::function<void(Texture, double)> ready;
    bool fallback = false;
    std::function<void(const std::string&)> metadata = {};
};

class ProbeQueue : public std::enable_shared_from_this<ProbeQueue> {
public:
    void push(const std::shared_ptr<Probe>& probe) {
        pending_.push_back(probe);
        if (!busy_) next();
    }
private:
    std::deque<std::weak_ptr<Probe>> pending_;
    bool busy_ = false;
    struct Request {
        std::shared_ptr<ProbeQueue> queue;
        std::weak_ptr<Probe> target;
        sigc::connection timeout;
    };

    static void finish(GObject* source, GAsyncResult* result, gpointer data) {
        std::unique_ptr<Request> request(static_cast<Request*>(data));
        request->timeout.disconnect();
        auto* process = G_SUBPROCESS(source);
        GBytes* bytes = nullptr;
        const bool ok = g_subprocess_communicate_finish(process, result, &bytes, nullptr, nullptr)
                        && g_subprocess_get_successful(process);
        ui_guard("chat media probe", [&] {
            auto probe = request->target.lock();
            if (!probe) return;
            // Fade-ins can start black. Retry with the literal opening frame
            // if the short scan found nothing or filters are unavailable.
            if (probe->file.kind == Kind::Video && probe->poster && !probe->fallback &&
                (!ok || !bytes || !g_bytes_get_size(bytes))) {
                probe->fallback = true;
                request->queue->pending_.push_front(probe);
                return;
            }
            Texture poster;
            double seconds = 0;
            if (ok && bytes && g_bytes_get_size(bytes)) {
                if (probe->poster) {
                    poster = Gdk::Texture::create_from_bytes(Glib::wrap(bytes, true));
                } else {
                    std::string value(static_cast<const char*>(g_bytes_get_data(bytes, nullptr)),
                                      g_bytes_get_size(bytes));
                    if (probe->metadata) {
                        probe->metadata(value);
                        return;
                    }
                    seconds = g_ascii_strtod(value.c_str(), nullptr);
                }
            }
            if (probe->ready) probe->ready(poster, seconds);
        });
        if (bytes) g_bytes_unref(bytes);
        request->queue->busy_ = false;
        ui_guard("next chat media probe", [&] { request->queue->next(); });
    }

    void next() {
        while (!pending_.empty()) {
            auto probe = pending_.front().lock();
            pending_.pop_front();
            if (!probe) continue;
            const auto& path = probe->file.path;
            if (!media::valid(probe->workspace, probe->file)) continue;
            // Fixed programs, local demuxers and argv only. No shell, network
            // protocols, playlists, or workspace-provided executables.
            const char* video[] = {"/usr/bin/ffmpeg", "-nostdin", "-v", "error",
                "-protocol_whitelist", "file", "-format_whitelist", "mov,matroska,webm,avi",
                "-threads", "1", "-t", "1.5", "-i", path.c_str(), "-map", "0:v:0", "-frames:v", "1",
                "-vf", probe->fallback ? "scale=1440:1440:force_original_aspect_ratio=decrease"
                    : "blackframe=amount=0:threshold=95,"
                      "metadata=mode=select:key=lavfi.blackframe.pblack:value=97:function=less,"
                      "scale=1440:1440:force_original_aspect_ratio=decrease",
                "-threads", "1", "-c:v", "mjpeg", "-q:v", "3", "-f", "image2pipe", "pipe:1", nullptr};
            const char* audio[] = {"/usr/bin/ffprobe", "-v", "error",
                "-protocol_whitelist", "file", "-format_whitelist", "wav,mp3,flac,ogg,mov,matroska,webm,avi",
                "-show_entries", "format=duration", "-of", "csv=p=0", path.c_str(), nullptr};
            const char* svg[] = {"/usr/bin/rsvg-convert", "-a", "-w", "2048", "-h", "2048", nullptr};
            const char* pdf[] = {"/usr/bin/pdftoppm", "-singlefile", "-f", "1", "-l", "1",
                "-scale-to", "960", "-png", path.c_str(), nullptr};
            const char* info[] = {"/usr/bin/pdfinfo", "-enc", "UTF-8", path.c_str(), nullptr};
            auto* launcher = g_subprocess_launcher_new(GSubprocessFlags(
                G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE));
            const char** argv = probe->poster ? video : audio;
            if (probe->file.kind == Kind::Svg) {
                // stdin gives librsvg no base URI for resolving external files.
                g_subprocess_launcher_set_stdin_file_path(launcher, path.c_str());
                argv = svg;
            } else if (probe->file.kind == Kind::Pdf) {
                g_subprocess_launcher_setenv(launcher, "LC_ALL", "C", true);
                argv = probe->poster ? pdf : info;
            }
            auto* process = g_subprocess_launcher_spawnv(launcher, argv, nullptr);
            g_object_unref(launcher);
            if (!process) {
                if (probe->ready) probe->ready({}, 0);
                continue;
            }
            busy_ = true;
            auto* request = new Request{shared_from_this(), probe, {}};
            request->timeout = Glib::signal_timeout().connect([process] {
                g_subprocess_force_exit(process);
                return false;
            }, 6000);
            g_subprocess_communicate_async(process, nullptr, nullptr, finish, request);
            g_object_unref(process);
            return;
        }
    }
};

// The transcript controls width. Neither a native-size texture nor the video
// controls should dictate the minimum sidebar width or a fixed preview height.
class MediaSize final : public Gtk::DrawingArea {
public:
    explicit MediaSize(int max_height) : Glib::ObjectBase(typeid(MediaSize)), max_height_(max_height) {}
    void aspect(double ratio) {
        if (ratio > 0 && ratio != aspect_) {
            aspect_ = ratio;
            queue_resize();
        }
    }
private:
    int max_height_;
    double aspect_ = 16.0 / 9;
    Gtk::SizeRequestMode get_request_mode_vfunc() const override {
        return Gtk::SizeRequestMode::HEIGHT_FOR_WIDTH;
    }
    void measure_vfunc(Gtk::Orientation orientation, int width, int& minimum, int& natural,
                       int& min_baseline, int& nat_baseline) const override {
        min_baseline = nat_baseline = -1;
        minimum = natural = orientation == Gtk::Orientation::VERTICAL
            ? std::clamp(static_cast<int>(std::round(std::max(width, 1) / aspect_)), 64, max_height_)
            : 0;
    }
};

// GtkMediaControls needs a stream for its timeline, transport and volume.
// This idle stream has no file or playback pipeline. Its play virtual hands
// off to the shared player. gtkmm has no public MediaStream constructor.
struct IdleStream {
    GtkMediaStream parent;
    MediaPreview* row;
};
struct IdleStreamClass { GtkMediaStreamClass parent; };
G_DEFINE_TYPE(IdleStream, idle_stream, GTK_TYPE_MEDIA_STREAM)
void idle_stream_init(IdleStream*) {}
gboolean activate_row(GtkMediaStream* stream);
void idle_stream_class_init(IdleStreamClass* klass) {
    klass->parent.play = activate_row;
    klass->parent.seek = [](GtkMediaStream* stream, gint64 position) {
        gtk_media_stream_update(stream, position);
        gtk_media_stream_seek_success(stream);
    };
    klass->parent.update_audio = [](GtkMediaStream*, gboolean, double) {};
}
} // namespace

// Only the active row owns playback. Switching between audio and video
// always releases the previous decoder first.
class ChatPlayer {
public:
    explicit ChatPlayer(AudioOutput output) : audio_(output) {}
    void start(MediaPreview& row);
    ChatAudio* audio(const MediaPreview& row) {
        return owner_ == &row && !stream_ ? &audio_ : nullptr;
    }
    void stop(MediaPreview& row);
    Glib::RefPtr<Gtk::MediaFile> active(const MediaPreview& row) const {
        return owner_ == &row ? stream_ : nullptr;
    }
    std::shared_ptr<ProbeQueue> probes = std::make_shared<ProbeQueue>();
private:
    ChatAudio audio_;
    MediaPreview* owner_ = nullptr;
    Glib::RefPtr<Gdk::Surface> surface_;
    Glib::RefPtr<Gtk::MediaFile> stream_;
    std::vector<sigc::connection> signals_;
};

class MediaPreview final : public Gtk::Box {
public:
    MediaPreview(const std::filesystem::path& workspace, const media::Reference& ref,
                 std::shared_ptr<ChatPlayer> player)
        : Gtk::Box(Gtk::Orientation::VERTICAL), workspace_(workspace),
          file_(ref.file), player_(std::move(player)) {
        if (!valid()) throw std::runtime_error("Media no longer available");
        add_css_class("chat-media");
        set_hexpand(true);
        const auto title = ref.caption.empty() ? file_.path.filename().string() : ref.caption;
        auto* header = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 8);
        header->add_css_class("media-header");
        auto* kind = Gtk::make_managed<Gtk::Label>(file_.kind == Kind::Video ? "VIDEO" :
                                                  file_.kind == Kind::Audio ? "AUDIO" :
                                                  file_.kind == Kind::Pdf ? "PDF" :
                                                  file_.kind == Kind::Svg ? "SVG" : "IMAGE");
        kind->add_css_class("media-kind");
        header->append(*kind);
        caption_ = Gtk::make_managed<Gtk::Label>(title);
        caption_->set_ellipsize(Pango::EllipsizeMode::END);
        caption_->set_xalign(0);
        caption_->set_hexpand(true);
        caption_->set_tooltip_text(title + "\n" + file_.path.string());
        header->append(*caption_);
        append(*header);

        if (file_.kind != Kind::Audio) build_visual(title);
        auto* open = Gtk::make_managed<Gtk::Button>();
        open->set_icon_name("document-open-symbolic");
        open->set_tooltip_text("Open in default app");
        auto open_file = [this] {
            ui_guard("open chat media", [&] {
                if (!valid() || !g_app_info_launch_default_for_uri(
                        Gio::File::create_for_path(file_.path.string())->get_uri().c_str(), nullptr, nullptr))
                    caption_->set_text("Cannot open file");
            });
        };
        open->signal_clicked().connect(open_file);
        if (file_.kind == Kind::Svg) {
            auto* browser = Gtk::make_managed<Gtk::Button>();
            browser->set_icon_name("web-browser-symbolic");
            browser->set_tooltip_text("Open SVG in MonkeyByte browser");
            browser->signal_clicked().connect([this] {
                ui_guard("open SVG in browser", [&] {
                    if (!valid() || !activate_action("chat.open-svg",
                            Glib::Variant<Glib::ustring>::create(file_.path.string())))
                        caption_->set_text("Cannot open SVG");
                });
            });
            header->append(*browser);
        }
        header->append(*open);
        if (file_.kind == Kind::Pdf || file_.kind == Kind::Svg) {
            picture_->set_cursor("pointer");
            auto click = Gtk::GestureClick::create();
            click->set_button(GDK_BUTTON_PRIMARY);
            click->signal_released().connect([open_file](int, double, double) { open_file(); });
            picture_->add_controller(click);
            preview_document(*header);
            return;
        }
        if (file_.kind == Kind::Image) return;

        if (file_.kind == Kind::Audio) {
            build_audio();
        } else {
            idle_ = Glib::wrap(GTK_MEDIA_STREAM(g_object_new(idle_stream_get_type(), nullptr)));
            reinterpret_cast<IdleStream*>(idle_->gobj())->row = this;
            idle_->stream_prepared(true, true, false, 0);
            controls_ = Gtk::make_managed<Gtk::MediaControls>(idle_);
            controls_->add_css_class("media-controls");
            append(*controls_);
            play_->signal_clicked().connect([this] { activate_player(); });
            poster_job_ = std::make_shared<Probe>(Probe{workspace_, file_, true,
                [this](Texture poster, double) {
                    if (has_frame_) return;
                    if (poster) {
                        size_->aspect(poster->get_intrinsic_aspect_ratio());
                        if (!player_->active(*this)) picture_->set_paintable(poster);
                    } else picture_->set_tooltip_text("First frame unavailable");
                }});
            player_->probes->push(poster_job_);
        }
        duration_job_ = std::make_shared<Probe>(Probe{workspace_, file_, false,
            [this](Texture, double seconds) {
                if (!std::isfinite(seconds) || seconds <= 0 || seconds > 1e8) return;
                if (timeline_) {
                    if (!player_->audio(*this)) set_progress(timeline_->get_value(), seconds);
                    return;
                }
                idle_->stream_unprepared();
                idle_->stream_prepared(true, true, true,
                                       static_cast<gint64>(seconds * G_USEC_PER_SEC));
            }});
        player_->probes->push(duration_job_);
        signal_unmap().connect([this] {
            ui_guard("stop hidden media", [&] { player_->stop(*this); });
        });
    }

    void activate_player() {
        ui_guard("play chat media", [&] {
            if (valid()) player_->start(*this);
            else caption_->set_text("Media unavailable");
        });
    }

    ~MediaPreview() override {
        if (idle_) reinterpret_cast<IdleStream*>(idle_->gobj())->row = nullptr;
        player_->stop(*this);
    }

private:
    friend class ChatPlayer;
    std::filesystem::path workspace_;
    media::File file_;
    std::shared_ptr<ChatPlayer> player_;
    std::shared_ptr<Probe> poster_job_, duration_job_;
    Glib::RefPtr<Gtk::MediaStream> idle_;
    Gtk::MediaControls* controls_ = nullptr;
    Gtk::Label* caption_ = nullptr;
    Gtk::Button* play_ = nullptr;
    Gtk::Overlay* visual_ = nullptr;
    MediaSize* size_ = nullptr;
    Gtk::Picture* picture_ = nullptr;
    bool has_frame_ = false;
    bool valid() const {
        return media::valid(workspace_, file_);
    }

    Gtk::Scale* timeline_ = nullptr;
    Gtk::ScaleButton* volume_ = nullptr;
    Gtk::Label* time_ = nullptr;
    Gtk::Image* transport_ = nullptr;
    double duration_ = 0;
    bool paused_ = false;
    bool ended_ = false;

    static std::string clock_text(double seconds) {
        const auto n = static_cast<int>(seconds);
        return std::format("{}:{:02}", n / 60, n % 60);
    }

    void set_progress(double position, double duration) {
        if (duration > 0 && duration != duration_) {
            duration_ = duration;
            timeline_->set_range(0, duration);
            timeline_->set_sensitive(true);
        }
        timeline_->set_value(position);
        time_->set_text(clock_text(position) + " / " +
                        (duration_ ? clock_text(duration_) : "–:––"));
    }

    void set_transport(bool playing) {
        transport_->set_from_icon_name(playing ? "media-playback-pause-symbolic" :
            ended_ ? "media-playlist-repeat-symbolic" : "media-playback-start-symbolic");
        play_->set_tooltip_text(playing ? "Pause audio" : ended_ ? "Replay audio" : "Play audio");
    }

    void finish_audio(bool success) {
        player_->stop(*this);
        ended_ = success;
        set_progress(success ? duration_ : 0, duration_);
        set_transport(false);
        if (!success) time_->set_text("Playback unavailable");
    }

    void build_audio() {
        auto* bar = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 12);
        bar->add_css_class("audio-bar");
        play_ = Gtk::make_managed<Gtk::Button>();
        play_->add_css_class("audio-play");
        play_->set_valign(Gtk::Align::CENTER);
        transport_ = Gtk::make_managed<Gtk::Image>();
        transport_->set_pixel_size(26);
        play_->set_child(*transport_);
        set_transport(false);
        play_->signal_clicked().connect([this] {
            ui_guard("toggle chat audio", [&] {
                if (auto* audio = player_->audio(*this)) {
                    paused_ = !paused_;
                    if (!audio->pause(paused_)) finish_audio(false);
                    else set_transport(!paused_);
                } else activate_player();
            });
        });
        bar->append(*play_);
        auto* center = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::VERTICAL, 2);
        center->set_hexpand(true);
        center->set_valign(Gtk::Align::CENTER);
        timeline_ = Gtk::make_managed<Gtk::Scale>(Gtk::Orientation::HORIZONTAL);
        timeline_->set_draw_value(false);
        timeline_->set_sensitive(false);
        timeline_->set_tooltip_text("Seek audio");
        timeline_->set_increments(1, 5);
        timeline_->signal_change_value().connect([this](Gtk::ScrollType, double value) {
            ui_guard("seek chat audio", [&] {
                const double target = std::clamp(value, 0.0, duration_);
                if (auto* audio = player_->audio(*this)) {
                    if (!audio->seek(target)) return finish_audio(false);
                } else if (ended_) {
                    ended_ = false;
                    set_transport(false);
                }
                set_progress(target, duration_);
            });
            return true;
        }, false);
        center->append(*timeline_);
        time_ = Gtk::make_managed<Gtk::Label>();
        time_->set_xalign(0);
        time_->set_ellipsize(Pango::EllipsizeMode::END);
        time_->add_css_class("audio-time");
        set_progress(0, 0);
        center->append(*time_);
        bar->append(*center);
        volume_ = Gtk::make_managed<Gtk::ScaleButton>(0., 1., 0.05,
            std::vector<Glib::ustring>{"audio-volume-muted-symbolic", "audio-volume-high-symbolic",
                                      "audio-volume-low-symbolic", "audio-volume-medium-symbolic"});
        volume_->set_value(1);
        volume_->set_valign(Gtk::Align::CENTER);
        volume_->set_tooltip_text("Audio volume");
        volume_->signal_value_changed().connect([this](double value) {
            ui_guard("change chat audio volume", [&] {
                if (auto* audio = player_->audio(*this); audio && !audio->volume(value))
                    finish_audio(false);
            });
        });
        if (!g_file_test("/usr/bin/mpv", G_FILE_TEST_IS_EXECUTABLE)) {
            play_->set_sensitive(false);
            play_->set_tooltip_text("Install mpv for inline audio or open in the default app");
        }
        bar->append(*volume_);
        append(*bar);
    }

    void preview_document(Gtk::Box& header) {
        poster_job_ = std::make_shared<Probe>(Probe{workspace_, file_, true,
            [this](Texture texture, double) {
                if (!texture) {
                    visual_->set_visible(false);
                    caption_->set_text(caption_->get_text() + " (preview unavailable)");
                    return;
                }
                size_->aspect(texture->get_intrinsic_aspect_ratio());
                picture_->set_paintable(texture);
            }});
        if (file_.kind == Kind::Pdf) {
            auto* count = Gtk::make_managed<Gtk::Label>();
            header.insert_child_after(*count, *caption_);
            duration_job_ = std::make_shared<Probe>(Probe{workspace_, file_, false, {}, false,
                [this, count](const std::string& output) {
                    std::istringstream lines(output);
                    for (std::string line; std::getline(lines, line);) {
                        if (line.starts_with("Pages:")) {
                            const auto pages = g_ascii_strtoull(line.c_str()+6, nullptr, 10);
                            if (pages) count->set_text(std::to_string(pages) +
                                                       (pages == 1 ? " page" : " pages"));
                        } else if (line.starts_with("Title:")) {
                            const auto pos = line.find_first_not_of(" \t", 6);
                            if (pos != line.npos && line.size() <= 512 &&
                                g_utf8_validate(line.c_str(), line.size(), nullptr))
                                caption_->set_text(line.substr(pos));
                        }
                    }
                }});
            player_->probes->push(duration_job_);
        }
        player_->probes->push(poster_job_);
    }

    void build_visual(const std::string& title) {
        visual_ = Gtk::make_managed<Gtk::Overlay>();
        visual_->set_overflow(Gtk::Overflow::HIDDEN);
        size_ = Gtk::make_managed<MediaSize>(file_.kind == Kind::Pdf ? 480 : 4096);
        visual_->set_child(*size_);
        picture_ = Gtk::make_managed<Gtk::Picture>();
        picture_->set_alternative_text(title);
        picture_->set_can_shrink(true);
        picture_->set_content_fit(Gtk::ContentFit::CONTAIN);
        visual_->add_overlay(*picture_);
        append(*visual_);
        if (file_.kind == Kind::Video) {
            visual_->add_css_class("video-poster");
            // Keep the center button and transport controls separate click targets.
            picture_->set_cursor("pointer");
            auto click = Gtk::GestureClick::create();
            click->set_button(GDK_BUTTON_PRIMARY);
            click->signal_released().connect([this](int, double, double) {
                ui_guard("toggle chat video", [&] {
                    auto stream = player_->active(*this);
                    if (!stream) {
                        activate_player();
                    } else if (stream->get_ended()) {
                        if (stream->is_seekable()) {
                            stream->seek(0);
                            stream->play();
                        } else {
                            activate_player();
                        }
                    } else if (stream->get_playing()) {
                        stream->pause();
                    } else {
                        stream->play();
                    }
                });
            });
            picture_->add_controller(click);
            play_ = Gtk::make_managed<Gtk::Button>();
            auto* icon = Gtk::make_managed<Gtk::Image>();
            icon->set_from_icon_name("media-playback-start-symbolic");
            icon->set_pixel_size(30);
            play_->set_child(*icon);
            play_->add_css_class("video-play");
            play_->set_tooltip_text("Play video");
            play_->set_halign(Gtk::Align::CENTER);
            play_->set_valign(Gtk::Align::CENTER);
            visual_->add_overlay(*play_);
            return;
        }

        if (file_.kind == Kind::Svg || file_.kind == Kind::Pdf) return;
        int width = 0, height = 0;
        if (!gdk_pixbuf_get_file_info(file_.path.c_str(), &width, &height) ||
            width < 1 || height < 1 || static_cast<int64_t>(width)*height > 48000000)
            throw std::runtime_error("Image too large or unreadable");
        const auto pixbuf = Gdk::Pixbuf::create_from_file(
            file_.path.string(), std::min(width, 2048), std::min(height, 2048));
        picture_->set_paintable(Gdk::Texture::create_for_pixbuf(pixbuf));
        size_->aspect(static_cast<double>(width) / height);
    }

};

namespace {
gboolean activate_row(GtkMediaStream* stream) {
    if (auto* row = reinterpret_cast<IdleStream*>(stream)->row) row->activate_player();
    return FALSE; // The active MediaFile owns the playing state.
}
} // namespace

void ChatPlayer::stop(MediaPreview& row) {
    if (owner_ != &row) return;
    owner_ = nullptr;
    if (row.timeline_) {
        audio_.stop();
        row.paused_ = false;
        row.ended_ = false;
        row.set_progress(0, row.duration_);
        row.set_transport(false);
        return;
    }
    for (auto& signal : signals_) signal.disconnect();
    signals_.clear();
    stream_->pause();
    row.idle_->set_volume(stream_->get_volume());
    row.idle_->set_muted(stream_->get_muted());
    row.idle_->update(0);
    row.controls_->set_media_stream(row.idle_);
    if (row.visual_) {
        auto frame = std::const_pointer_cast<Gdk::Paintable>(stream_->get_current_image());
        if (frame && frame.get() != stream_.get() && frame->get_intrinsic_width() > 0) {
            row.has_frame_ = true;
            row.picture_->set_paintable(frame);
        } else row.picture_->set_paintable({});
        row.play_->set_visible(true);
        if (surface_) stream_->unrealize(surface_);
        surface_.reset();
    }
    stream_->clear();
    // GTK can retain the prior duration across clear() + set_filename().
    // Release the backend before opening another clip in this player.
    stream_.reset();
}

void ChatPlayer::start(MediaPreview& row) {
    if (owner_) stop(*owner_);
    owner_ = &row;
    if (row.timeline_) {
        const auto offset = row.ended_ || row.timeline_->get_value() >= row.duration_
            ? 0.0 : row.timeline_->get_value();
        row.ended_ = false;
        row.set_progress(offset, row.duration_);
        row.set_transport(true);
        if (!audio_.start(row.file_.path, offset, row.volume_->get_value(),
                [&row](double t, double duration) {
                    // MPV can report a buffered position behind the selected
                    // seek point while paused. Keep the user's thumb still.
                    row.set_progress(row.paused_ ? row.timeline_->get_value() : t, duration);
                },
                [&row](bool ok) { row.finish_audio(ok); }))
            row.finish_audio(false);
        return;
    }
    stream_ = Gtk::MediaFile::create();
    const auto offset = row.idle_->get_timestamp();
    signals_.push_back(stream_->property_prepared().signal_changed().connect([this,&row,offset] {
        ui_guard("chat media prepared", [&] {
            if (!stream_->is_prepared()) return;
            if (row.visual_) row.size_->aspect(stream_->get_intrinsic_aspect_ratio());
            if (offset > 0 && stream_->is_seekable()) stream_->seek(offset);
        });
    }));
    signals_.push_back(stream_->property_error().signal_changed().connect([this,&row] {
        ui_guard("chat media error", [&] {
            if (gtk_media_stream_get_error(GTK_MEDIA_STREAM(stream_->gobj())))
                row.caption_->set_text("Playback unavailable");
        });
    }));
    stream_->set_filename(row.file_.path.string());
    // §ChatGain (2026-12-25) GTK skips writes equal to its default 1.0.
    // GStreamer can then inherit a quiet mixer level despite a full slider.
    // Start at zero before play so the row's level reaches the new backend.
    stream_->set_volume(0.0);
    stream_->set_volume(row.idle_->get_volume());
    stream_->set_muted(row.idle_->get_muted());
    if (row.visual_) {
        row.play_->set_visible(false);
        if (auto* native = row.get_native()) surface_ = native->get_surface();
        if (surface_) stream_->realize(surface_);
        row.picture_->set_paintable(stream_);
    }
    row.controls_->set_media_stream(stream_);
    stream_->play();
}

std::shared_ptr<ChatPlayer> make_chat_player(AudioOutput output) {
    return std::make_shared<ChatPlayer>(output);
}

Gtk::Widget& make_media_preview(const std::filesystem::path& workspace,
                                const media::Reference& ref,
                                const std::shared_ptr<ChatPlayer>& player) {
    return *Gtk::make_managed<MediaPreview>(workspace, ref, player ? player : make_chat_player());
}

} // namespace monkeybyte
