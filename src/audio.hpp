#pragma once
#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <span>
#include <vector>

namespace audio {
constexpr int sample_rate = 48000;
enum class Encoding { pcm8, pcm16, pcm24, pcm32, float32 };
std::vector<float> mono_frames(const uint8_t* data, size_t frames, unsigned channels,
                               Encoding encoding, bool microphone = false);

class PacketClock {
  public:
    int64_t locate(std::optional<int64_t> device, int64_t arrival, int64_t duration,
                   bool continuous);

  private:
    std::optional<int64_t> last_;
    int64_t next_ = 0;
};

// One independent mono source feeding a shared 48 kHz stereo render endpoint.
class LivePipe {
  public:
    explicit LivePipe(unsigned rate) : rate_(rate) {}
    void push(std::span<const float> samples);
    void render_stereo(std::span<float> output);
    size_t queued() const { return queue_.size(); }

  private:
    unsigned rate_;
    std::deque<float> queue_;
    double phase_ = 0;
    bool primed_ = false;
};

// Packet boundaries and output frames share the same 48 kHz monotonic timeline.
class Track {
  public:
    void push(int64_t first, unsigned rate, std::vector<float> samples, bool continuous);
    float sample(int64_t frame);

  private:
    struct Packet {
        int64_t first, end;
        std::vector<float> samples;
        bool joins_next = false;
    };
    std::deque<Packet> packets_;
};

class Mixer {
  public:
    int16_t mix(float playback, float microphone);

  private:
    struct Level {
        float peak = 0, gain = 1;
        float apply(float input);
    };
    Level playback_, microphone_;
    float limiter_ = 1;
};
} // namespace audio
