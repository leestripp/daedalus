#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <vector>

namespace monkeybyte {

// §CHIMPFLOW — substitutable audio boundary. Production uses PipeWire; unit
// tests use a fake, so no microphone/speaker is needed for orchestration.
class AudioBackend {
public:
    virtual ~AudioBackend() = default;

    virtual void start_recording() = 0;
    virtual std::vector<float> stop_recording() = 0;
    virtual void play(std::uint32_t sample_rate, std::vector<float> samples,
                      std::function<void()> on_drained) = 0;
    virtual void stop_playback() = 0;
    virtual void set_volume(float volume) = 0;
};

// Apply the user's linear playback gain. ChimpFlow already normalizes speech,
// so unity gain must leave its decoded samples untouched. A gain of 0.5 is
// -6.02 dB; zero is silence.
void apply_playback_volume(std::span<float> samples, float volume);

// Construction initializes PipeWire only; no device/stream opens until a
// recording or playback operation is requested.
std::shared_ptr<AudioBackend> make_pipewire_audio();

} // namespace monkeybyte
