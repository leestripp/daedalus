#include "monkeybyte/ui/chat/ChatMessage.h"

#include "monkeybyte/ui/chat/Markdown.h"
#include "monkeybyte/ui/UiGuard.h"

#include <algorithm>
#include <filesystem>
#include <vector>

namespace monkeybyte {
// §ChatMedia 2026-12-21. One lazy decoder per ConversationView. Never
// allocate a pipeline for every row bound by the ListView factory.
void ChatPlayer::stop(Gtk::Box& owner) {
    if (owner_ != &owner) return;
    error_.disconnect();
    stream_->pause();
    if (poster_) {
        auto frame = std::const_pointer_cast<Gdk::Paintable>(stream_->get_current_image());
        if (frame && frame.get() != stream_.get() && frame->get_intrinsic_width() > 0) {
            poster_->set_paintable(frame);
            poster_->set_visible(true);
        }
        video_.set_media_stream({});
        owner.remove(video_);
    } else {
        controls_.set_media_stream({});
        owner.remove(controls_);
    }
    stream_->clear();
    play_->set_visible(true);
    owner_ = nullptr;
    poster_ = nullptr;
    play_ = nullptr;
}

void ChatPlayer::start(Gtk::Box& owner, Gtk::Button& play, Gtk::Label& caption,
                       Gtk::Picture* poster, const std::string& path) {
    if (owner_) stop(*owner_);
    if (!stream_) stream_ = Gtk::MediaFile::create();
    owner_ = &owner;
    poster_ = poster;
    play_ = &play;
    play.set_visible(false);
    // Bind controls only after opening the new source. Attaching a seek
    // slider to a cleared stream can seek before GStreamer has a player.
    error_ = stream_->property_error().signal_changed().connect([this,&caption] {
        ui_guard("media error", [&] {
            if (gtk_media_stream_get_error(GTK_MEDIA_STREAM(stream_->gobj())))
                caption.set_text("Playback unavailable — try Open");
        });
    });
    stream_->set_filename(path);
    if (poster) {
        poster->set_visible(false);
        video_.set_autoplay(false);
        video_.set_size_request(-1,220);
        video_.set_media_stream(stream_);
        owner.prepend(video_);
    } else {
        controls_.set_media_stream(stream_);
        owner.prepend(controls_);
    }
    stream_->play();
}


namespace {

// Markdown rendering must never crash the app: GLib aborts when a C++
// exception escapes a signal handler (stream deltas render inside timeout
// callbacks), so a renderer bug degrades to escaped plain text instead.
std::string safe_pango(const std::string& raw) {
    try {
        return Markdown::to_pango(raw);
    } catch (const std::exception&) {
        return Glib::Markup::escape_text(raw);
    }
}

class MediaPreview final : public Gtk::Box {
public:
    MediaPreview(const std::filesystem::path& workspace, const media::Reference& ref,
                 std::shared_ptr<ChatPlayer> player)
        : Gtk::Box(Gtk::Orientation::VERTICAL, 4), player_(std::move(player)) {
        const auto path = ref.file.path.string();
        const auto file = media::resolve(workspace, path);
        if (!file || file->path != ref.file.path || file->kind != ref.file.kind)
            throw std::runtime_error("Media no longer available");
        const auto title = ref.caption.empty() ? file->path.filename().string() : ref.caption;
        auto* bar = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 6);
        auto* caption = Gtk::make_managed<Gtk::Label>(title);
        caption->set_ellipsize(Pango::EllipsizeMode::END);
        caption->set_xalign(0);
        caption->set_hexpand(true);
        caption->set_tooltip_text(path);
        bar->append(*caption);
        if (file->kind == media::Kind::Image) {
            int width = 0, height = 0;
            if (!gdk_pixbuf_get_file_info(path.c_str(), &width, &height) ||
                width < 1 || height < 1 || static_cast<int64_t>(width)*height > 48000000)
                throw std::runtime_error("Image too large or unreadable");
            auto pixbuf = Gdk::Pixbuf::create_from_file(path, 1024, 768);
            auto* picture = Gtk::make_managed<Gtk::Picture>();
            picture->set_paintable(Gdk::Texture::create_for_pixbuf(pixbuf));
            picture->set_alternative_text(title);
            picture->set_can_shrink(true);
            picture->set_content_fit(Gtk::ContentFit::CONTAIN);
            picture->add_css_class("message-image");
            auto* frame = Gtk::make_managed<Gtk::Overlay>();
            const int compact = std::min(height, 240);
            frame->set_size_request(-1, compact);
            frame->add_overlay(*picture);
            append(*frame);
            auto* expand = Gtk::make_managed<Gtk::ToggleButton>("Expand");
            expand->signal_toggled().connect([expand,frame,compact] {
                ui_guard("expand preview", [&] {
                    bool large = expand->get_active();
                    frame->set_size_request(-1, large ? 520 : compact);
                    expand->set_label(large ? "Shrink" : "Expand");
                });
            });
            bar->append(*expand);
        } else {
            Gtk::Picture* poster = nullptr;
            if (file->kind == media::Kind::Video) {
                poster = Gtk::make_managed<Gtk::Picture>();
                poster->set_content_fit(Gtk::ContentFit::CONTAIN);
                poster->set_size_request(-1,220);
                poster->set_visible(false);
                append(*poster);
            }
            auto* play = Gtk::make_managed<Gtk::Button>(poster ? "Play video" : "Play audio");
            play->signal_clicked().connect([this,workspace,path,play,caption,poster] {
                ui_guard("play chat media", [&] {
                    auto current = media::resolve(workspace,path);
                    if (!current || current->path != path || !player_) {
                        caption->set_text("Media unavailable");
                        return;
                    }
                    player_->start(*this,*play,*caption,poster,path);
                });
            });
            bar->append(*play);
            signal_unmap().connect([this] {
                ui_guard("stop hidden media", [&] { if (player_) player_->stop(*this); });
            });
        }
        auto* open = Gtk::make_managed<Gtk::Button>("Open");
        open->set_tooltip_text(path);
        open->signal_clicked().connect([workspace,path,caption] {
            ui_guard("open chat media", [&] {
                auto current = media::resolve(workspace,path);
                if (!current || current->path != path ||
                    !g_app_info_launch_default_for_uri(Gio::File::create_for_path(path)->get_uri().c_str(),
                                                       nullptr, nullptr))
                    caption->set_text("Cannot open file");
            });
        });
        bar->append(*open);
        append(*bar);
    }

    ~MediaPreview() override {
        if (player_) player_->stop(*this);
    }
private:
    std::shared_ptr<ChatPlayer> player_;
};

// §READ-IMAGE — one ![alt](path) attachment reference in user text.
// Same bracket-scanning shape as daedalus's find_image_references, but
// only existing local files are lifted out as thumbnails; anything else
// (URLs, missing files) stays in the text untouched.
struct ImageRef {
    std::string path;
    size_t start; // of "!["
    size_t end;   // one past ")"
};

std::vector<ImageRef> find_local_images(const std::string& text) {
    std::vector<ImageRef> refs;
    size_t pos = 0;
    while (true) {
        const size_t start = text.find("![", pos);
        if (start == std::string::npos) break;
        const size_t link_start = text.find("](", start);
        if (link_start == std::string::npos) break;
        const size_t link_end = text.find(")", link_start + 2);
        if (link_end == std::string::npos) break;
        std::string path =
            text.substr(link_start + 2, link_end - link_start - 2);
        const size_t first = path.find_first_not_of(" \t");
        const size_t last = path.find_last_not_of(" \t");
        if (first != std::string::npos) {
            path = path.substr(first, last - first + 1);
            std::error_code ec;
            if (std::filesystem::is_regular_file(path, ec))
                refs.push_back({path, start, link_end + 1});
        }
        pos = link_end + 1;
    }
    return refs;
}

// Longest-edge cap for chat thumbnails (px). Textures load at full size;
// the Picture scales down for display.
constexpr int kThumbMax = 320;

// §MSG-HEADERS — human label for a message's `_meta.source` ("kind:id").
// Returns "" for origins that need no header: the assistant's own voice,
// bare system messages, and legacy messages persisted before headers
// existed. The kind-specific wording is the whole point of the envelope —
// an A2A peer or a trigger must not read like a fresh interactive prompt.
std::string origin_label(const std::string& source,
                         const std::string& received_at) {
    std::string label;
    const auto colon = source.find(':');
    const std::string kind = source.substr(0, colon);
    const std::string id =
        colon == std::string::npos ? "" : source.substr(colon + 1);
    if (source == "system:context-status") {
        label = "Context status";
    } else if (source.empty() || source == "assistant" || source == "system") {
        return ""; // no header for the conversation's own voices
    } else if (kind == "user") {
        label = "You"; // "user" or "user:<name>" — this host's own user
    } else if (kind == "a2a") {
        label = "From " + id + " (A2A)";
    } else if (kind == "trigger") {
        label = "Trigger: " + id;
    } else if (!id.empty()) {
        label = "From " + id + " (" + kind + ")";
    } else {
        label = source; // unknown bare kind — show it verbatim
    }
    if (!received_at.empty()) label += " · " + received_at;
    return label;
}

} // namespace

// set_markup() itself throws Glib::Error on unparseable markup/invalid UTF-8
// (agent output embeds arbitrary bytes, e.g. raw HTTP bodies) — and several
// call sites are Glib timeout/idle callbacks where an escape aborts the
// process. Degrade to plain escaped text instead.
void ChatMessage::render(const std::string& pango) {
    try {
        label_.set_markup(pango);
    } catch (const std::exception&) {
        label_.set_text(raw_);
    }
}

ChatMessage::~ChatMessage() {
    // clear_history() can drop a bubble mid-stream; without this the 500 ms
    // caret timeout would fire on a destroyed widget (use-after-free).
    caret_timer_.disconnect();
}

ChatMessage::ChatMessage(Role role, std::shared_ptr<ChatPlayer> player)
    : Gtk::Box(Gtk::Orientation::VERTICAL), role_(role), player_(std::move(player)) {
    add_css_class(role == Role::User ? "message-user" : "message-assistant");
    set_margin_top(4);
    set_margin_bottom(4);
    set_margin_start(8);
    set_margin_end(8);

    label_.set_halign(Gtk::Align::FILL); // wrap at the real bubble width,
    label_.set_wrap(true);               // not the content requisition
    label_.set_wrap_mode(Pango::WrapMode::WORD_CHAR); // break long code tokens
    label_.set_selectable(true);
    label_.set_xalign(0.0f);

    // §MSG-HEADERS — origin header sits above thumbnails and body.
    origin_label_.set_visible(false); // shown on demand by set_origin()
    origin_label_.set_xalign(0.0f);
    origin_label_.add_css_class("message-origin");
    prepend(origin_label_);

    images_.set_orientation(Gtk::Orientation::VERTICAL);
    images_.set_spacing(4);
    images_.set_visible(false); // shown on demand by show_user_text()
    append(images_);
    append(label_);

    // right-click → Copy Text (§7.3)
    auto menu_click = Gtk::GestureClick::create();
    menu_click->set_button(GDK_BUTTON_SECONDARY);
    menu_click->signal_pressed().connect(
        [this](int, double x, double y) { show_copy_menu(x, y); });
    add_controller(menu_click);
}

void ChatMessage::show_copy_menu(double x, double y) {
    auto menu = Gio::Menu::create();
    auto group = Gio::SimpleActionGroup::create();
    menu->append("Copy Text", "msg.copy");
    group->add_action("copy", [this] {
        get_clipboard()->set_text(raw_);
    });
    insert_action_group("msg", group);
    auto* popover = Gtk::make_managed<Gtk::PopoverMenu>(menu);
    popover->set_parent(*this);
    popover->set_has_arrow(false);
    popover->set_pointing_to(Gdk::Rectangle(
        static_cast<int>(x), static_cast<int>(y), 1, 1));
    popover->popup();
}

void ChatMessage::set_origin(const std::string& source,
                             const std::string& received_at) {
    const std::string label = origin_label(source, received_at);
    origin_label_.set_text(label);
    origin_label_.set_visible(!label.empty());
}

void ChatMessage::set_text(const std::string& text) {
    // ListView recycles rows: clear all state belonging to the previous item.
    caret_timer_.disconnect();
    streaming_ = false;
    stream_markup_.clear();
    caret_on_ = false;
    label_.set_selectable(true);
    while (auto* child = images_.get_first_child()) images_.remove(*child);
    images_.set_visible(false);
    label_.set_visible(true);
    raw_ = text;
    if (role_ == Role::User) {
        show_user_text(text); // plain + thumbnails, newlines preserved (§7.3)
    } else {
        render(safe_pango(raw_));
    }
}

// §READ-IMAGE — lift ![alt](path) attachments out of the visible text and
// show them as thumbnails above it. A bubble that is only attachments
// shows no text label at all.
void ChatMessage::show_user_text(const std::string& text) {
    // Rebuild from scratch: set_text is the single entry point for both
    // live sends and history restore.
    const auto refs = find_local_images(text);
    std::string display = text;
    // Erase back-to-front so earlier offsets stay valid; thumbnails are
    // collected and appended afterwards so they keep document order.
    std::vector<Gtk::Picture*> pictures;
    for (auto it = refs.rbegin(); it != refs.rend(); ++it) {
        Glib::RefPtr<Gdk::Texture> texture;
        try {
            texture =
                Gdk::Texture::create_from_file(Gio::File::create_for_path(it->path));
        } catch (const Glib::Error&) {
            continue; // unreadable/corrupt: leave the markup in the text
        }
        display.erase(it->start, it->end - it->start);

        auto* pic = Gtk::make_managed<Gtk::Picture>();
        const int w = texture->get_width();
        const int h = texture->get_height();
        if (w > 0 && h > 0) {
            const double scale =
                std::min(1.0, kThumbMax / static_cast<double>(std::max(w, h)));
            pic->set_size_request(static_cast<int>(w * scale),
                                  static_cast<int>(h * scale));
        }
        pic->set_paintable(texture);
        pic->set_content_fit(Gtk::ContentFit::CONTAIN);
        pic->set_can_shrink(true);
        pic->set_halign(Gtk::Align::START);
        pic->add_css_class("message-image");
        pic->set_tooltip_text(it->path);
        pictures.push_back(pic);
    }
    for (auto it = pictures.rbegin(); it != pictures.rend(); ++it) {
        images_.append(**it);
        images_.set_visible(true);
    }

    // Drop lines left blank by erased references, then surrounding space.
    std::string cleaned;
    size_t line_start = 0;
    while (line_start <= display.size()) {
        const size_t nl = display.find('\n', line_start);
        const std::string line = display.substr(
            line_start, nl == std::string::npos ? nl : nl - line_start);
        if (line.find_first_not_of(" \t\r") != std::string::npos) {
            if (!cleaned.empty()) cleaned += '\n';
            cleaned += line;
        }
        if (nl == std::string::npos) break;
        line_start = nl + 1;
    }

    if (cleaned.empty()) {
        label_.set_visible(false); // attachments only
    } else {
        label_.set_text(cleaned);
    }
}

void ChatMessage::show_previews(const std::filesystem::path& workspace,
                                const std::vector<media::Reference>& previews) {
    auto add_text = [this](std::string text) {
        const auto begin = text.find_first_not_of("\r\n");
        if (begin == std::string::npos) return;
        text = text.substr(begin, text.find_last_not_of("\r\n")-begin+1);
        auto* part = Gtk::make_managed<Gtk::Label>();
        part->set_xalign(0);
        part->set_wrap(true);
        part->set_wrap_mode(Pango::WrapMode::WORD_CHAR);
        part->set_selectable(true);
        part->set_markup(safe_pango(text));
        images_.append(*part);
    };
    size_t offset = 0;
    for (const auto& ref : previews) {
        add_text(raw_.substr(offset, ref.begin-offset));
        if (ref.duplicate) {
            add_text(ref.caption.empty() ? ref.file.path.filename().string() : ref.caption);
        } else {
            try {
                images_.append(*Gtk::make_managed<MediaPreview>(workspace,ref,player_));
            } catch (const std::exception&) {
                add_text(raw_.substr(ref.begin,ref.end-ref.begin));
            }
        }
        offset = ref.end;
    }
    add_text(raw_.substr(offset));
    images_.set_visible(true);
    label_.set_visible(false);
}

void ChatMessage::append_text(const std::string& delta) {
    raw_ += delta;
    if (!streaming_) {
        streaming_ = true;
        // While streaming, set_markup() recreates the label's Pango layout on
        // every delta and caret blink. A selectable label clicked mid-swap can
        // hit GTK's selection code with a null layout
        // (gdk_pango_layout_get_clip_region assertion → crash), so selection
        // is only enabled again in finalize().
        label_.set_selectable(false);
        caret_timer_ = Glib::signal_timeout().connect(
            [this] {
                caret_on_ = !caret_on_;
                // §Caret 2026-12-17. Only change opacity. Removing the glyph
                // at a wrap boundary resized the whole conversation twice a second.
                render(stream_markup_ + (caret_on_ ? " ▌" : " <span alpha=\"1\">▌</span>"));
                return streaming_; // stop when finalized
            },
            500);
    }
    caret_on_ = true;
    stream_markup_ = safe_pango(raw_);
    render(stream_markup_ + " ▌");
}

void ChatMessage::finalize() {
    streaming_ = false;
    caret_timer_.disconnect();
    stream_markup_.clear();
    render(safe_pango(raw_));
    label_.set_selectable(true); // layout is stable again — see append_text()
}

} // namespace monkeybyte
