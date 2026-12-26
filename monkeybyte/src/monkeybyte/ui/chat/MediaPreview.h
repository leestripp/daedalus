#pragma once

#include "monkeybyte/backend/ChatMedia.h"
#include "ChatAudio.h"

#include <memory>

namespace Gtk { class Widget; }

namespace monkeybyte {

class ChatPlayer;
std::shared_ptr<ChatPlayer> make_chat_player(AudioOutput output = AudioOutput::System);
Gtk::Widget& make_media_preview(const std::filesystem::path& workspace,
                                const media::Reference& ref,
                                const std::shared_ptr<ChatPlayer>& player);

} // namespace monkeybyte
