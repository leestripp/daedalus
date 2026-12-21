#pragma once

#include "monkeybyte/backend/ChatMedia.h"

#include <memory>

namespace Gtk { class Widget; }

namespace monkeybyte {

class ChatPlayer;
std::shared_ptr<ChatPlayer> make_chat_player();
Gtk::Widget& make_media_preview(const std::filesystem::path& workspace,
                                const media::Reference& ref,
                                const std::shared_ptr<ChatPlayer>& player);

} // namespace monkeybyte
