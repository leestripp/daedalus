#include "monkeybyte/ui/chat/ChatMessage.h"

#include "monkeybyte/ui/chat/Markdown.h"
#include "MediaPreview.h"
#include "monkeybyte/ui/UiGuard.h"

#include <algorithm>
#include <filesystem>
#include <vector>

namespace monkeybyte {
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

Gtk::Label& markdown_label(const std::string& markup) {
    auto* label = Gtk::make_managed<Gtk::Label>();
    label->set_xalign(0);
    label->set_wrap(true);
    label->set_wrap_mode(Pango::WrapMode::WORD_CHAR);
    label->set_selectable(true);
    label->set_markup(markup);
    return *label;
}

// GTK normally measures scrolled content at its minimum width. In a chat
// panel that leaves stale height after resize, or clips the bottom row when
// the scrollbar appears. Ask the grid at its actual available width.
class ChatBlockScroll final : public Gtk::ScrolledWindow {
public:
    explicit ChatBlockScroll(bool table) : Glib::ObjectBase(typeid(ChatBlockScroll)) {
        set_policy(Gtk::PolicyType::AUTOMATIC, Gtk::PolicyType::NEVER);
        set_overlay_scrolling(false);
        set_child(grid);
        grid.set_valign(Gtk::Align::START);
        if (table) grid.add_css_class("chat-table");
        grid.set_column_spacing(1);
        grid.set_row_spacing(1);
    }
    Gtk::Grid grid;
private:
    Gtk::SizeRequestMode get_request_mode_vfunc() const override {
        return Gtk::SizeRequestMode::HEIGHT_FOR_WIDTH;
    }
    void measure_vfunc(Gtk::Orientation axis, int width, int& minimum, int& natural,
                       int& min_base, int& nat_base) const override {
        min_base = nat_base = -1;
        if (axis == Gtk::Orientation::HORIZONTAL) {
            minimum = natural = 0;
            return;
        }
        int required, preferred, a, b;
        grid.measure(Gtk::Orientation::HORIZONTAL, -1, required, preferred, a, b);
        grid.measure(axis, std::max(width, required), minimum, natural, a, b);
        if (width < required) {
            int bar_min, bar_nat;
            get_hscrollbar()->measure(axis, -1, bar_min, bar_nat, a, b);
            minimum += bar_min;
            natural += bar_nat;
        }
    }
};

class CopyCodeButton final : public Gtk::Button {
public:
    explicit CopyCodeButton(const std::string& source) {
        add_css_class("flat");
        add_css_class("copy-code");
        set_tooltip_text("Copy code");
        icon_.set_from_icon_name("edit-copy-symbolic");
        content_.append(icon_);
        content_.append(label_);
        set_child(content_);
        signal_clicked().connect([this, source] {
            ui_guard("copy chat code", [&] {
                get_clipboard()->set_text(source);
                reset_.disconnect();
                icon_.set_from_icon_name("object-select-symbolic");
                label_.set_text("Copied");
                reset_ = Glib::signal_timeout().connect([this] {
                    ui_guard("reset copy code", [&] {
                        icon_.set_from_icon_name("edit-copy-symbolic");
                        label_.set_text("Copy");
                    });
                    return false;
                }, 1600);
            });
        });
    }
    ~CopyCodeButton() override { reset_.disconnect(); }

private:
    Gtk::Box content_{Gtk::Orientation::HORIZONTAL, 5};
    Gtk::Image icon_;
    Gtk::Label label_{"Copy"};
    sigc::connection reset_;
};

void append_code(Gtk::Box& box, const Markdown::Block& block) {
    const auto& code = *block.code;
    auto* panel = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::VERTICAL);
    panel->add_css_class("chat-code");
    panel->set_overflow(Gtk::Overflow::HIDDEN);
    auto* header = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 8);
    header->add_css_class("code-header");
    auto* language = Gtk::make_managed<Gtk::Label>();
    language->set_text(code.language.empty() ? "Code" : code.language);
    language->add_css_class("code-language");
    language->set_ellipsize(Pango::EllipsizeMode::END);
    language->set_xalign(0);
    language->set_hexpand(true);
    header->append(*language);
    header->append(*Gtk::make_managed<CopyCodeButton>(code.source));
    panel->append(*header);
    auto* scroll = Gtk::make_managed<ChatBlockScroll>(false);
    auto& text = markdown_label(block.markup);
    text.add_css_class("code-body");
    text.set_wrap(false);
    text.set_hexpand(true);
    scroll->grid.attach(text, 0, 0);
    panel->append(*scroll);
    box.append(*panel);
}

void append_block(Gtk::Box& box, const Markdown::Block& block) {
    if (block.code) {
        append_code(box, block);
        return;
    }
    if (block.rows.empty()) {
        box.append(markdown_label(block.markup));
        return;
    }
    auto* scroll = Gtk::make_managed<ChatBlockScroll>(true);
    for (size_t i = 0; i < block.rows.size(); ++i) {
        const auto& row = block.rows[i];
        for (size_t j = 0; j < row.size(); ++j) {
            auto& label = markdown_label(row[j].markup);
            // Give larger tables enough width to scroll by readable columns.
            const int base = row.size() > 3 ? 12 : 7;
            const int chars = static_cast<int>(label.get_text().size());
            label.set_width_chars(!i ? std::clamp(chars + 1, base, 20) : base);
            label.set_max_width_chars(32);
            label.set_xalign(row[j].alignment);
            label.set_hexpand(true);
            label.add_css_class(!i ? "heading" : i % 2 ? "odd" : "even");
            scroll->grid.attach(label, j, i);
        }
    }
    box.append(*scroll);
}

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
    images_.set_spacing(8);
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
    remove_css_class("has-media");
    raw_ = text;
    if (role_ == Role::User) {
        show_user_text(text); // plain + thumbnails, newlines preserved (§7.3)
    } else {
        label_.set_text(""); // append_text or finalize renders the new item once.
    }
}

// §READ-IMAGE — lift ![alt](path) attachments out of the visible text and
// show them as thumbnails above it. A bubble that is only attachments
// shows no text label at all.
void ChatMessage::show_user_text(const std::string& text) {
    // Rebuild from scratch: set_text is the single entry point for both
    // live sends and history restore.
    const auto refs = find_local_images(text);
    if (refs.empty()) {
        label_.set_text(text);
        return;
    }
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
        auto* prose = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::VERTICAL, 8);
        prose->add_css_class("media-prose");
        for (const auto& block : Markdown::blocks(text)) append_block(*prose, block);
        images_.append(*prose);
    };
    size_t offset = 0;
    for (const auto& ref : previews) {
        add_text(raw_.substr(offset, ref.begin-offset));
        if (ref.duplicate && (ref.file.kind == media::Kind::Image ||
                              ref.file.kind == media::Kind::Svg || ref.file.kind == media::Kind::Pdf) &&
            raw_[ref.begin] == '[') {
            // Codex often follows an inline image with a full-resolution link.
            auto* open = Gtk::make_managed<Gtk::Button>();
            open->add_css_class("flat");
            auto* label = Gtk::make_managed<Gtk::Label>();
            label->set_text(ref.caption.empty() ? ref.file.path.filename().string() : ref.caption);
            label->set_wrap(true);
            label->set_wrap_mode(Pango::WrapMode::WORD_CHAR);
            label->add_css_class("link");
            open->set_child(*label);
            open->set_tooltip_text(ref.file.path.string());
            open->signal_clicked().connect([workspace, file = ref.file, label] {
                ui_guard("open shared media", [&] {
                    if (!media::valid(workspace, file) || !g_app_info_launch_default_for_uri(
                            Gio::File::create_for_path(file.path.string())->get_uri().c_str(), nullptr, nullptr))
                        label->set_text("Cannot open media");
                });
            });
            images_.append(*open);
        } else if (ref.duplicate) {
            add_text(ref.caption.empty() ? ref.file.path.filename().string() : ref.caption);
        } else {
            try {
                images_.append(make_media_preview(workspace, ref, player_));
                add_css_class("has-media");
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
    const auto blocks = Markdown::blocks(raw_);
    if (blocks.size() == 1 && !blocks.front().code && blocks.front().rows.empty()) {
        render(blocks.front().markup);
    } else if (!blocks.empty()) {
        for (const auto& block : blocks) append_block(images_, block);
        images_.set_visible(true);
        label_.set_visible(false);
    }
    label_.set_selectable(true); // layout is stable again — see append_text()
}

} // namespace monkeybyte
