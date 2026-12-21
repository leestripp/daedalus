#pragma once

#include "monkeybyte/backend/ChatMedia.h"
#include <workbench/types/HistoryEntry.h>

#include <cstdint>
#include <giomm/liststore.h>
#include <glibmm/object.h>
#include <sigc++/sigc++.h>
#include <string>
#include <unordered_map>
#include <vector>

namespace monkeybyte {

// One tool call's lifecycle data. This is presentation-neutral session data,
// shared by the controller, model and recycled ToolCard rows.
struct ToolInfo {
    std::string id;
    std::string name;
    std::string args;
    std::string result;
    std::string status;
    std::string live_output;
    bool done = false;
    bool success = false;
};

enum class ConversationKind { User, Assistant, Tool, Info, Welcome };

// Stable logical row. GTK factories retain a reference only while binding a
// visible row; widgets never become the owners of conversation state.
class ConversationItem final : public Glib::Object {
public:
    std::uint64_t id = 0;
    ConversationKind kind = ConversationKind::Info;
    std::string text;
    std::string source;
    std::string received_at;
    ToolInfo tool;
    std::vector<media::Reference> previews;
    std::filesystem::path workspace;
    bool streaming = false;
    sigc::signal<void()> signal_changed;

    static Glib::RefPtr<ConversationItem> create(std::uint64_t id,
                                                  ConversationKind kind) {
        auto item = Glib::make_refptr_for_instance<ConversationItem>(
            new ConversationItem);
        item->id = id;
        item->kind = kind;
        return item;
    }
};

// Worker-prepared display rows. Constructing Glib objects and assigning stable
// IDs does not require GTK; the subsequent ListStore splice is GTK-confined.
struct PreparedConversation {
    std::vector<Glib::RefPtr<ConversationItem>> rows;
    std::unordered_map<std::uint64_t, std::size_t> positions;
    int user_turns = 0;
    int message_count = 0;
};

// Unified, ordered conversation state. The class has no GTK dependency: its
// Gio::ListStore is also directly consumable by a virtualized Gtk::ListView.
// Model/store mutation is GTK-confined; history projection runs on the loader.
class ConversationModel {
public:
    ConversationModel();

    Glib::RefPtr<Gio::ListStore<ConversationItem>> store() const {
        return store_;
    }
    std::uint64_t revision() const { return revision_; }
    sigc::signal<void(std::uint64_t)> signal_item_changed;
    std::size_t size() const;
    int user_turns() const { return user_turns_; }
    int message_count() const { return message_count_; }

    void clear();
    void set_workspace(const std::filesystem::path& workspace) {
        workspace_ = workspace;
        seen_.clear();
    }
    static PreparedConversation prepare_history(
        const std::vector<workbench::HistoryEntry>& history,
        const std::filesystem::path& workspace = {});
    void replace_history(PreparedConversation prepared);
    // Test/component convenience; production history uses prepare_history()
    // on AgentHistoryLoader before crossing to GTK.
    void replace_history(
        const std::vector<workbench::HistoryEntry>& history);
    void remove_welcome();

    std::uint64_t append_user(const std::string& text,
                              const std::string& source,
                              const std::string& received_at = {});
    std::uint64_t append_assistant(const std::string& text,
                                   const std::string& source = {},
                                   const std::string& received_at = {});
    std::uint64_t append_info(const std::string& text);
    std::uint64_t append_tool(const ToolInfo& info);

    std::uint64_t ensure_active_assistant();
    void append_assistant_delta(const std::string& delta);
    void finalize_active_assistant();
    bool active_assistant_has_text() const;
    std::uint64_t active_assistant_id() const {
        return active_assistant_id_;
    }

    bool update_tool(const ToolInfo& info);
    Glib::RefPtr<ConversationItem> item_at(std::size_t position) const;

private:
    std::uint64_t append_item(
        const Glib::RefPtr<ConversationItem>& item);
    void notify(const Glib::RefPtr<ConversationItem>& item);
    void rebuild_positions();
    Glib::RefPtr<ConversationItem> find_item(std::uint64_t id) const;

    Glib::RefPtr<Gio::ListStore<ConversationItem>> store_;
    std::unordered_map<std::uint64_t, std::size_t> positions_;
    std::unordered_map<std::string, std::uint64_t> tool_rows_;
    std::uint64_t active_assistant_id_ = 0;
    std::uint64_t revision_ = 0;
    std::filesystem::path workspace_;
    media::Seen seen_;
    int user_turns_ = 0;
    int message_count_ = 0;
};

} // namespace monkeybyte
