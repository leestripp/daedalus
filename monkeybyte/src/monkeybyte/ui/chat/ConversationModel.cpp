#include "monkeybyte/ui/chat/ConversationModel.h"

#include <atomic>
#include <utility>

namespace monkeybyte {
namespace {
std::atomic<std::uint64_t> next_id{1};
std::uint64_t allocate_id() {
    return next_id.fetch_add(1, std::memory_order_relaxed);
}
} // namespace

ConversationModel::ConversationModel()
    : store_(Gio::ListStore<ConversationItem>::create()) {
    append_item(ConversationItem::create(allocate_id(), ConversationKind::Welcome));
}

std::size_t ConversationModel::size() const {
    return store_->get_n_items();
}

Glib::RefPtr<ConversationItem> ConversationModel::item_at(
    std::size_t position) const {
    return store_->get_item(static_cast<guint>(position));
}

void ConversationModel::rebuild_positions() {
    positions_.clear();
    for (guint i = 0; i < store_->get_n_items(); ++i)
        positions_[store_->get_item(i)->id] = i;
}

Glib::RefPtr<ConversationItem> ConversationModel::find_item(
    std::uint64_t id) const {
    const auto it = positions_.find(id);
    return it == positions_.end() ? nullptr : item_at(it->second);
}

std::uint64_t ConversationModel::append_item(
    const Glib::RefPtr<ConversationItem>& item) {
    positions_[item->id] = store_->get_n_items();
    store_->append(item);
    ++revision_;
    return item->id;
}

void ConversationModel::notify(
    const Glib::RefPtr<ConversationItem>& item) {
    if (!item) return;
    const auto it = positions_.find(item->id);
    if (it == positions_.end()) return;
    item->signal_changed.emit();
    signal_item_changed.emit(item->id);
    ++revision_;
}

void ConversationModel::remove_welcome() {
    for (guint i = 0; i < store_->get_n_items(); ++i) {
        if (store_->get_item(i)->kind != ConversationKind::Welcome) continue;
        store_->remove(i);
        rebuild_positions();
        ++revision_;
        return;
    }
}

void ConversationModel::clear() {
    seen_.clear();
    store_->remove_all();
    positions_.clear();
    tool_rows_.clear();
    active_assistant_id_ = 0;
    user_turns_ = 0;
    message_count_ = 0;
    append_item(ConversationItem::create(allocate_id(), ConversationKind::Welcome));
}

PreparedConversation ConversationModel::prepare_history(
    const std::vector<workbench::HistoryEntry>& history, const std::filesystem::path& workspace) {
    media::Seen seen;
    PreparedConversation prepared;
    prepared.rows.reserve(history.size() + 1);
    for (const auto& entry : history) {
        if (entry.role == "system" || entry.content.empty()) continue;
        const bool user = entry.role == "user";
        const auto id = allocate_id();
        auto item = ConversationItem::create(
            id, user ? ConversationKind::User : ConversationKind::Assistant);
        item->text = entry.content;
        if (user) seen.clear();
        else {
            item->workspace = workspace;
            item->previews = media::references(workspace, item->text, seen);
        }
        item->source = entry.source;
        item->received_at = entry.received_at;
        prepared.positions[id] = prepared.rows.size();
        prepared.rows.push_back(std::move(item));
        if (user) ++prepared.user_turns;
        ++prepared.message_count;
    }
    if (prepared.rows.empty()) {
        const auto id = allocate_id();
        prepared.positions[id] = 0;
        prepared.rows.push_back(
            ConversationItem::create(id, ConversationKind::Welcome));
    }
    return prepared;
}

void ConversationModel::replace_history(PreparedConversation prepared) {
    active_assistant_id_ = 0;
    tool_rows_.clear();
    user_turns_ = prepared.user_turns;
    message_count_ = prepared.message_count;
    positions_ = std::move(prepared.positions);
    // One model transaction avoids asking GtkListView to re-anchor thousands
    // of times. All expensive row/string construction happened on the worker.
    store_->splice(0, store_->get_n_items(), prepared.rows);
    ++revision_;
}

void ConversationModel::replace_history(
    const std::vector<workbench::HistoryEntry>& history) {
    replace_history(prepare_history(history, workspace_));
}

std::uint64_t ConversationModel::append_user(
    const std::string& text, const std::string& source,
    const std::string& received_at) {
    remove_welcome();
    active_assistant_id_ = 0;
    auto item = ConversationItem::create(allocate_id(), ConversationKind::User);
    item->text = text;
    item->source = source;
    item->received_at = received_at;
    seen_.clear();
    ++user_turns_;
    ++message_count_;
    return append_item(item);
}

std::uint64_t ConversationModel::append_assistant(
    const std::string& text, const std::string& source,
    const std::string& received_at) {
    remove_welcome();
    active_assistant_id_ = 0;
    auto item = ConversationItem::create(allocate_id(), ConversationKind::Assistant);
    item->text = text;
    item->source = source;
    item->received_at = received_at;
    item->workspace = workspace_;
    item->previews = media::references(workspace_, text, seen_);
    ++message_count_;
    return append_item(item);
}

std::uint64_t ConversationModel::append_info(const std::string& text) {
    remove_welcome();
    active_assistant_id_ = 0;
    auto item = ConversationItem::create(allocate_id(), ConversationKind::Info);
    item->text = text;
    return append_item(item);
}

std::uint64_t ConversationModel::append_tool(const ToolInfo& info) {
    remove_welcome();
    active_assistant_id_ = 0;
    auto item = ConversationItem::create(allocate_id(), ConversationKind::Tool);
    item->tool = info;
    if (!info.id.empty()) tool_rows_[info.id] = item->id;
    return append_item(item);
}

std::uint64_t ConversationModel::ensure_active_assistant() {
    if (active_assistant_id_ != 0 && find_item(active_assistant_id_))
        return active_assistant_id_;
    remove_welcome();
    auto item = ConversationItem::create(allocate_id(), ConversationKind::Assistant);
    item->streaming = true;
    active_assistant_id_ = item->id;
    return append_item(item);
}

void ConversationModel::append_assistant_delta(const std::string& delta) {
    auto item = find_item(ensure_active_assistant());
    item->text += delta;
    item->streaming = true;
    notify(item);
}

void ConversationModel::finalize_active_assistant() {
    if (active_assistant_id_ == 0) return;
    auto item = find_item(active_assistant_id_);
    active_assistant_id_ = 0;
    if (!item) return;
    item->streaming = false;
    item->workspace = workspace_;
    item->previews = media::references(workspace_, item->text, seen_);
    ++message_count_;
    notify(item);
}

bool ConversationModel::active_assistant_has_text() const {
    auto item = find_item(active_assistant_id_);
    return item && !item->text.empty();
}

bool ConversationModel::update_tool(const ToolInfo& info) {
    const auto row = tool_rows_.find(info.id);
    if (row == tool_rows_.end()) return false;
    auto item = find_item(row->second);
    if (!item) return false;
    item->tool = info;
    notify(item);
    return true;
}

} // namespace monkeybyte
