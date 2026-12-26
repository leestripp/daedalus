#pragma once

#include <gio/gio.h>
#include <sigc++/connection.h>
#include <filesystem>
#include <functional>
#include <string>

namespace monkeybyte {

enum class AudioOutput { System, Null };

// One process per active transcript, never one decoder per visible card.
class ChatAudio {
public:
    explicit ChatAudio(AudioOutput output) : output_(output) {}
    ~ChatAudio() { stop(); }
    ChatAudio(const ChatAudio&) = delete;
    ChatAudio& operator=(const ChatAudio&) = delete;

    bool start(const std::filesystem::path& path, double offset, double volume,
               std::function<void(double, double)> progress,
               std::function<void(bool)> finished);
    void stop();
    bool pause(bool paused);
    bool seek(double seconds);
    bool volume(double level);

private:
    bool send_command(const std::string& line);
    bool receive();
    AudioOutput output_;
    GSubprocess* process_ = nullptr;
    int fd_ = -1;
    sigc::connection watch_;
    std::string pending_;
    double position_ = 0, duration_ = 0;
    std::function<void(double, double)> progress_;
    std::function<void(bool)> finished_;
};

} // namespace monkeybyte
