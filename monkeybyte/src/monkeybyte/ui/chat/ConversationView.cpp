#include "monkeybyte/ui/chat/ConversationView.h"

#include "monkeybyte/ui/chat/ChatMessage.h"
#include "MediaPreview.h"
#include "monkeybyte/ui/chat/ToolCard.h"

#include <algorithm>
#include <cmath>
#include <string>

namespace monkeybyte {
namespace {

// One recyclable row shell. Inactive presenters are hidden, so a visible row
// pays Pango/layout cost only for its actual item kind.
class ConversationRow final : public Gtk::Box {
public:
    explicit ConversationRow(const std::shared_ptr<ChatPlayer>& player)
        : Gtk::Box(Gtk::Orientation::VERTICAL),
          user_(ChatMessage::Role::User),
          assistant_(ChatMessage::Role::Assistant, player),
          tool_([] {
              ToolInfo info;
              info.done = true;
              return info;
          }()),
          info_(ChatMessage::Role::Assistant),
          welcome_(Gtk::Orientation::VERTICAL, 4) {
        set_name("conversation-row");
        for (auto* widget : {static_cast<Gtk::Widget*>(&user_),
                             static_cast<Gtk::Widget*>(&assistant_),
                             static_cast<Gtk::Widget*>(&tool_),
                             static_cast<Gtk::Widget*>(&info_),
                             static_cast<Gtk::Widget*>(&welcome_)}) {
            widget->set_visible(false);
            append(*widget);
        }
        welcome_.set_valign(Gtk::Align::CENTER);
        welcome_.set_vexpand(true);
        auto* hi = Gtk::make_managed<Gtk::Label>("👋 Welcome to MonkeyByte!");
        auto* sub = Gtk::make_managed<Gtk::Label>(
            "Send a message to the selected CLI.");
        sub->set_wrap(true);
        sub->set_justify(Gtk::Justification::CENTER);
        sub->add_css_class("muted");
        welcome_.append(*hi);
        welcome_.append(*sub);
    }

    ~ConversationRow() override {
        change_connection_.disconnect();
    }

    void bind(const Glib::RefPtr<ConversationItem>& item) {
        change_connection_.disconnect();
        item_ = item;
        render();
        if (item_) {
            change_connection_ = item_->signal_changed.connect(
                [this] { render(); });
        }
    }

    void render() {
        const auto& item = item_;
        user_.set_visible(false);
        assistant_.set_visible(false);
        tool_.set_visible(false);
        info_.set_visible(false);
        welcome_.set_visible(false);
        if (!item) return;

        switch (item->kind) {
        case ConversationKind::User:
            bind_message(user_, *item);
            user_.set_visible(true);
            break;
        case ConversationKind::Assistant:
            bind_message(assistant_, *item);
            assistant_.set_visible(true);
            break;
        case ConversationKind::Info:
            info_.set_origin("", "");
            info_.set_text(item->text);
            info_.finalize();
            info_.set_visible(true);
            break;
        case ConversationKind::Tool:
            tool_.bind(item->tool);
            tool_.set_visible(true);
            break;
        case ConversationKind::Welcome:
            welcome_.set_visible(true);
            break;
        }
    }

    void unbind() {
        change_connection_.disconnect();
        item_.reset();
        assistant_.set_text(""); // Drop players and caret timers on recycle.
        user_.set_visible(false);
        assistant_.set_visible(false);
        tool_.set_visible(false);
        info_.set_visible(false);
        welcome_.set_visible(false);
    }

private:
    static void bind_message(ChatMessage& message,
                             const ConversationItem& item) {
        message.set_origin(item.source, item.received_at);
        message.set_text(item.text);
        if (item.streaming)
            message.append_text("");
        else if (!item.previews.empty())
            message.show_previews(item.workspace, item.previews);
        else if (item.kind == ConversationKind::Assistant)
            message.finalize();
    }

    Glib::RefPtr<ConversationItem> item_;
    sigc::connection change_connection_;
    ChatMessage user_;
    ChatMessage assistant_;
    ToolCard tool_;
    ChatMessage info_;
    Gtk::Box welcome_;
};

} // namespace

ConversationView::ConversationView(ConversationModel& model)
    : Gtk::Box(Gtk::Orientation::VERTICAL),
      model_(model),
      selection_(Gtk::NoSelection::create(model.store())),
      factory_(Gtk::SignalListItemFactory::create()) {
    set_name("agent-conversation-view");
    scroller_.set_name("agent-transcript");
    scroller_.set_policy(Gtk::PolicyType::NEVER, Gtk::PolicyType::AUTOMATIC);
    scroller_.set_vexpand(true);
    scroller_.set_hexpand(true);
    scroller_.set_propagate_natural_height(false);
    list_.set_name("agent-conversation-list");
    list_.set_vexpand(true);
    list_.set_hexpand(true);
    list_.set_model(selection_);
    list_.set_factory(factory_);
    list_.set_show_separators(false);
    list_.set_focusable(false);
    scroller_.set_child(list_);
    append(scroller_);

    jump_button_.set_name("agent-jump-latest");
    jump_button_.set_label("Jump to latest");
    jump_button_.set_halign(Gtk::Align::CENTER);
    jump_button_.set_margin_top(4);
    jump_button_.set_margin_bottom(4);
    jump_button_.add_css_class("suggested-action");
    jump_button_.set_visible(false);
    jump_button_.signal_clicked().connect(
        [this] { jump_to_latest(); });
    append(jump_button_);

    factory_->signal_setup().connect([player = make_chat_player()](const Glib::RefPtr<Gtk::ListItem>& row) {
        row->set_selectable(false);
        row->set_activatable(false);
        row->set_child(*Gtk::make_managed<ConversationRow>(player));
    });
    factory_->signal_bind().connect([](const Glib::RefPtr<Gtk::ListItem>& row) {
        auto* shell = dynamic_cast<ConversationRow*>(row->get_child());
        auto item = std::dynamic_pointer_cast<ConversationItem>(row->get_item());
        if (shell) shell->bind(item);
    });
    factory_->signal_unbind().connect(
        [](const Glib::RefPtr<Gtk::ListItem>& row) {
            auto* shell = dynamic_cast<ConversationRow*>(row->get_child());
            if (shell) shell->unbind();
        });

    known_size_ = model_.size();
    item_update_connection_ = model_.signal_item_changed.connect(
        [this](std::uint64_t) {
            if (following_) request_tail_scroll();
        });
    items_connection_ = model_.store()->signal_items_changed().connect(
        [this](guint position, guint removed, guint added) {
            on_items_changed(position, removed, added);
        });
    layout_connection_ = scroller_.get_vadjustment()->signal_changed().connect(
        [this] {
            // Height-for-width and ListView's estimated row heights can settle
            // over several frames. Re-request through the ONE follow path;
            // there are no timeout guesses or competing adjustment handlers.
            if (following_) request_tail_scroll();
        });
    adjustment_connection_ = scroller_.get_vadjustment()->signal_value_changed().connect(
        [this] {
            if (applying_follow_ || tail_scroll_pending_) return;
            const auto adjustment = scroller_.get_vadjustment();
            const double remaining = adjustment->get_upper() -
                                     adjustment->get_page_size() -
                                     adjustment->get_value();
            const bool at_tail = remaining <= 2.0;
            if (following_ != at_tail) {
                following_ = at_tail;
                if (following_) unseen_count_ = 0;
                update_jump_button();
            }
        });
}

ConversationView::~ConversationView() {
    if (tick_callback_id_ != 0) {
        list_.remove_tick_callback(tick_callback_id_);
        tick_callback_id_ = 0;
    }
    item_update_connection_.disconnect();
    layout_connection_.disconnect();
    adjustment_connection_.disconnect();
    items_connection_.disconnect();
}

void ConversationView::on_items_changed(guint position, guint removed,
                                        guint added) {
    const auto new_size = model_.size();
    // A whole-history splice is a jump from the welcome row to the tail.
    // GtkListView::scroll_to() must estimate/measure its way across that gap;
    // do the first positioning through the adjustment instead, then let the
    // next frame use scroll_to() from a nearby estimated position.
    if (position == 0 && added > 200)
        large_jump_ = true;
    const bool tail_affected = position + std::max(removed, added) >= known_size_;
    if (!following_ && new_size > known_size_ && tail_affected)
        unseen_count_ += new_size - known_size_;
    known_size_ = new_size;
    update_jump_button();
    if (following_ && tail_affected) request_tail_scroll();
}

void ConversationView::cancel_tail_scroll() {
    if (tick_callback_id_ != 0) {
        list_.remove_tick_callback(tick_callback_id_);
        tick_callback_id_ = 0;
    }
    tail_scroll_pending_ = false;
    applying_follow_ = false;
    large_jump_ = false;
    stable_follow_frames_ = 0;
}

void ConversationView::request_tail_scroll() {
    if (tail_scroll_pending_) return;
    tail_scroll_pending_ = true;
    applying_follow_ = true;
    stable_follow_frames_ = 0;
    last_follow_upper_ = -1.0;
    last_follow_page_ = -1.0;
    tick_callback_id_ = list_.add_tick_callback(
        [this](const Glib::RefPtr<Gdk::FrameClock>& clock) {
            return apply_tail_scroll(clock);
        });
}

bool ConversationView::apply_tail_scroll(
    const Glib::RefPtr<Gdk::FrameClock>&) {
    if (model_.size() == 0) return true;

    const auto adjustment = scroller_.get_vadjustment();
    const double tail_value = std::max(
        0.0, adjustment->get_upper() - adjustment->get_page_size());
    if (large_jump_) {
        adjustment->set_value(tail_value);
        large_jump_ = false;
    } else {
        list_.scroll_to(static_cast<guint>(model_.size() - 1),
                        Gtk::ListScrollFlags::NONE);
        adjustment->set_value(tail_value);
    }

    // GtkListView defers row placement and may revise its estimated height on
    // the following frame. Keep programmatic changes guarded until the same
    // geometry has produced an exact tail position for consecutive frames.
    const double upper = adjustment->get_upper();
    const double page = adjustment->get_page_size();
    const double remaining = upper - page - adjustment->get_value();
    const bool stable = std::abs(remaining) <= 2.0 &&
                        std::abs(upper - last_follow_upper_) < 0.5 &&
                        std::abs(page - last_follow_page_) < 0.5;
    stable_follow_frames_ = stable ? stable_follow_frames_ + 1 : 0;
    last_follow_upper_ = upper;
    last_follow_page_ = page;
    if (stable_follow_frames_ < 2) return true;

    tail_scroll_pending_ = false;
    tick_callback_id_ = 0;
    applying_follow_ = false;
    large_jump_ = false;
    unseen_count_ = 0;
    following_ = true;
    update_jump_button();
    return false;
}

void ConversationView::follow_tail() {
    if (following_) request_tail_scroll();
}

void ConversationView::jump_to_latest() {
    cancel_tail_scroll();
    following_ = true;
    unseen_count_ = 0;
    // Explicit jumps from far above the tail use the same two-step path as a
    // history restore; jumps while already near the tail stay one-step.
    large_jump_ = model_.size() > 200;
    update_jump_button();
    request_tail_scroll();
}

void ConversationView::restore_latest() {
    jump_to_latest();
}

void ConversationView::scroll_to_top() {
    cancel_tail_scroll();
    following_ = false;
    unseen_count_ = 0;
    scroller_.get_vadjustment()->set_value(0.0);
    update_jump_button();
}

void ConversationView::reset_for_workspace() {
    cancel_tail_scroll();
    following_ = true;
    unseen_count_ = 0;
    known_size_ = model_.size();
    update_jump_button();
}

void ConversationView::update_jump_button() {
    jump_button_.set_visible(!following_);
    if (unseen_count_ > 0)
        jump_button_.set_label("Jump to latest · " +
                               std::to_string(unseen_count_) + " new");
    else
        jump_button_.set_label("Jump to latest");
}

namespace {
void collect_mapped_labels(const Gtk::Widget& widget,
                           std::vector<std::string>& labels) {
    if (!widget.get_mapped()) return;
    if (auto* label = dynamic_cast<const Gtk::Label*>(&widget);
        label && label->get_mapped())
        labels.push_back(label->get_text());
    for (auto* child = widget.get_first_child(); child;
         child = child->get_next_sibling())
        collect_mapped_labels(*child, labels);
}
} // namespace

std::vector<std::string> ConversationView::mapped_label_text() const {
    std::vector<std::string> labels;
    for (auto* child = list_.get_first_child(); child;
         child = child->get_next_sibling())
        collect_mapped_labels(*child, labels);
    return labels;
}

std::size_t ConversationView::bound_row_count() const {
    std::size_t count = 0;
    for (auto* child = list_.get_first_child(); child;
         child = child->get_next_sibling())
        if (child->get_mapped()) ++count;
    return count;
}

} // namespace monkeybyte
