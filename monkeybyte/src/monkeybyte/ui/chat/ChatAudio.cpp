#include "ChatAudio.h"
#include "monkeybyte/ui/UiGuard.h"

#include <glibmm/main.h>
#include <nlohmann/json.hpp>
#include <sys/socket.h>
#include <unistd.h>
#include <cerrno>
#include <format>

namespace monkeybyte {
namespace {
using nlohmann::json;

std::string command(json args) {
    return json{{"command", std::move(args)}}.dump() + "\n";
}
} // namespace

bool ChatAudio::start(const std::filesystem::path& path, double offset, double volume,
                      std::function<void(double, double)> progress,
                      std::function<void(bool)> finished) {
    stop();
    // §ChatAudio (2026-12-26) GStreamer 1.28.2 decodebin3 aborts on some
    // ordinary MP3s. Keep all audio decoding out of the GTK process. Force
    // the validated format and disable discovery of sidecars and playlists.
    auto ext = path.extension().string();
    for (auto& c : ext) c = g_ascii_tolower(c);
    const auto format = ext == ".m4a" ? "mov" : ext == ".wav" ? "wav" :
        ext == ".mp3" ? "mp3" : ext == ".flac" ? "flac" :
        (ext == ".ogg" || ext == ".oga" || ext == ".opus") ? "ogg" : nullptr;
    if (!format) return false;
    const auto demux = std::format("--demuxer-lavf-format={}", format);
    const auto gain = std::format("--volume={}", volume * 100);
    const auto start_at = std::format("--start={:.6f}", offset);
    int sockets[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets) != 0) return false;
    auto* launcher = g_subprocess_launcher_new(GSubprocessFlags(
        G_SUBPROCESS_FLAGS_STDOUT_SILENCE | G_SUBPROCESS_FLAGS_STDERR_SILENCE));
    g_subprocess_launcher_take_fd(launcher, sockets[1], 3);
    process_ = g_subprocess_launcher_spawn(launcher, nullptr, "/usr/bin/mpv",
        "--no-config", "--no-terminal", "--no-video", "--no-ytdl", "--no-load-scripts",
        "--no-autoload-files", "--no-access-references", "--no-resume-playback",
        "--demuxer=lavf", demux.c_str(), "--input-ipc-client=fd://3",
        output_ == AudioOutput::Null ? "--ao=null" : "--audio-display=no",
        gain.c_str(), start_at.c_str(), "--", path.c_str(), nullptr);
    g_object_unref(launcher);
    fd_ = sockets[0];
    if (!process_ || !send_command(command({"observe_property", 1, "time-pos"}) +
                                   command({"observe_property", 2, "duration"}))) {
        stop();
        return false;
    }
    position_ = offset;
    duration_ = 0;
    progress_ = std::move(progress);
    finished_ = std::move(finished);
    using IO = Glib::IOCondition;
    watch_ = Glib::signal_io().connect([this](IO) {
        bool keep = false;
        ui_guard("audio player events", [&] { keep = receive(); });
        if (!keep && finished_) {
            auto notify = std::move(finished_);
            ui_guard("audio player disconnected", [&] { notify(false); });
        }
        return keep;
    }, fd_, IO::IO_IN | IO::IO_HUP | IO::IO_ERR);
    return true;
}

void ChatAudio::stop() {
    watch_.disconnect();
    if (fd_ >= 0) close(fd_);
    fd_ = -1;
    if (process_) {
        g_subprocess_force_exit(process_);
        g_clear_object(&process_);
    }
    pending_.clear();
    progress_ = {};
    finished_ = {};
}

bool ChatAudio::send_command(const std::string& line) {
    // Never stall GTK or deliver SIGPIPE if the decoder has gone away.
    return fd_ >= 0 && send(fd_, line.data(), line.size(), MSG_DONTWAIT | MSG_NOSIGNAL)
                        == static_cast<ssize_t>(line.size());
}

bool ChatAudio::pause(bool paused) {
    return send_command(command({"set_property", "pause", paused}));
}

bool ChatAudio::seek(double seconds) {
    return send_command(command({"seek", seconds, "absolute+exact"}));
}

bool ChatAudio::volume(double level) {
    return send_command(command({"set_property", "volume", level * 100}));
}

bool ChatAudio::receive() {
    char buffer[8192];
    const auto n = recv(fd_, buffer, sizeof buffer, MSG_DONTWAIT);
    if (n < 0) return errno == EINTR || errno == EAGAIN;
    if (!n) return false;
    pending_.append(buffer, n);
    while (true) {
        auto end = pending_.find('\n');
        if (end == std::string::npos) return pending_.size() < 65536;
        auto event = json::parse(pending_.begin(), pending_.begin() + end, nullptr, false);
        pending_.erase(0, end + 1);
        if (!event.is_object()) return false;
        if (event["event"] == "end-file") {
            auto notify = std::move(finished_);
            notify(event["reason"] == "eof");
            return false;
        }
        if (event["event"] != "property-change" || !event["data"].is_number()) continue;
        const auto value = event["data"].get<double>();
        if (value < 0 || value > 1e8) continue;
        if (event["name"] == "time-pos") position_ = value;
        if (event["name"] == "duration") duration_ = value;
        progress_(position_, duration_);
    }
}

} // namespace monkeybyte
