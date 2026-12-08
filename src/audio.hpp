#pragma once
#include <cstddef>
#include <cstdint>
#include <deque>
#include <vector>

namespace audio {
constexpr int sample_rate = 48000;
enum class Encoding { pcm8, pcm16, pcm24, pcm32, float32 };
std::vector<float> mono_frames(const uint8_t* data, size_t frames, unsigned channels,
                               Encoding encoding);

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
