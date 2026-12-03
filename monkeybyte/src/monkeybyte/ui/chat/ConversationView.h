#pragma once

#include "monkeybyte/ui/chat/ConversationModel.h"

#include <gtkmm.h>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace monkeybyte {

// Virtualized transcript and the ONLY conversation scrolling policy. Logical
// items live in ConversationModel; GTK owns widgets just for bound rows.
class ConversationView : public Gtk::Box {
public:
    explicit ConversationView(ConversationModel& model);
    ~ConversationView() override;

    void follow_tail();
    void jump_to_latest();
    void restore_latest();
    void scroll_to_top();
    void reset_for_workspace();

    bool following() const { return following_; }
    bool tail_scroll_pending() const { return tail_scroll_pending_; }
    std::size_t bound_row_count() const;
    std::size_t unseen_count() const { return unseen_count_; }
    std::vector<std::string> mapped_label_text() const;
    Gtk::ScrolledWindow& scroller() { return scroller_; }
    Gtk::ListView& list_view() { return list_; }

private:
    void request_tail_scroll();
    void cancel_tail_scroll();
    void update_jump_button();
    void on_items_changed(guint position, guint removed, guint added);
    bool apply_tail_scroll(const Glib::RefPtr<Gdk::FrameClock>& clock);

    ConversationModel& model_;
    Gtk::ScrolledWindow scroller_;
    Gtk::ListView list_;
    Gtk::Button jump_button_;
    Glib::RefPtr<Gtk::NoSelection> selection_;
    Glib::RefPtr<Gtk::SignalListItemFactory> factory_;
    sigc::connection items_connection_;
    sigc::connection item_update_connection_;
    sigc::connection adjustment_connection_;
    sigc::connection layout_connection_;
    guint tick_callback_id_ = 0;

    std::size_t known_size_ = 0;
    std::size_t unseen_count_ = 0;
    bool following_ = true;
    bool applying_follow_ = false;
    bool tail_scroll_pending_ = false;
    bool large_jump_ = false;
    double last_follow_upper_ = -1.0;
    double last_follow_page_ = -1.0;
    int stable_follow_frames_ = 0;
};

} // namespace monkeybyte
