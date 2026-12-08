#include "audio.hpp"
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <utility>

namespace audio {
namespace {
template <class T> T load(const uint8_t* bytes) {
    static_assert(std::endian::native == std::endian::little);
    T value;
    std::memcpy(&value, bytes, sizeof(value));
    return value;
}

float decode(const uint8_t*& data, Encoding encoding) {
    switch (encoding) {
    case Encoding::pcm8:
        return (static_cast<int>(*data++) - 128) / 128.0f;
    case Encoding::pcm16: {
        const auto value = load<int16_t>(data);
        data += 2;
        return value / 32768.0f;
    }
    case Encoding::pcm24: {
        int value = data[0] | (data[1] << 8) | (data[2] << 16);
        if (value >= 0x800000)
            value -= 0x1000000;
        data += 3;
        return value / 8388608.0f;
    }
    case Encoding::pcm32: {
        const auto value = load<int32_t>(data);
        data += 4;
        return value / 2147483648.0f;
    }
    case Encoding::float32: {
        const float value = load<float>(data);
        data += 4;
        return std::isfinite(value) ? std::clamp(value, -1.0f, 1.0f) : 0;
    }
    }
    return 0;
}
} // namespace
std::vector<float> mono_frames(const uint8_t* data, size_t frames, unsigned channels,
                               Encoding encoding) {
    std::vector<float> output(frames);
    for (float& sample : output) {
        for (unsigned ch = 0; ch < channels; ++ch)
            sample += decode(data, encoding);
        sample /= channels;
    }
    return output;
}

void Track::push(int64_t first, unsigned rate, std::vector<float> samples, bool continuous) {
    if (samples.empty())
        return;
    if (!packets_.empty()) {
        auto& last = packets_.back();
        if (first <= last.first)
            return;
        // The next timestamp measures the device's real rate, including drift.
        // Leave a hole for an idle loopback stream or a capture discontinuity.
        if (continuous && std::abs(first - last.end) <= sample_rate / 500) {
            last.end = first;
            last.joins_next = true;
        }
    }
    const auto duration =
        std::max<long long>(1, std::llround(samples.size() * double(sample_rate) / rate));
    packets_.push_back({first, first + duration, std::move(samples)});
}

float Track::sample(int64_t frame) {
    while (!packets_.empty() &&
           (packets_.front().end <= frame || (packets_.size() > 1 && packets_[1].first <= frame)))
        packets_.pop_front();
    if (packets_.empty() || frame < packets_.front().first)
        return 0;
    const auto& packet = packets_.front();
    const double index =
        (frame - packet.first) * double(packet.samples.size()) / (packet.end - packet.first);
    const size_t left = static_cast<size_t>(index);
    const float a = packet.samples[left];
    const float b = left + 1 < packet.samples.size() ? packet.samples[left + 1]
                    : packet.joins_next              ? packets_[1].samples.front()
                                                     : a;
    return std::lerp(a, b, static_cast<float>(index - left));
}

float Mixer::Level::apply(float input) {
    // Speech peak follower (~0.6 s release), with at most 6 dB of boost.
    peak = std::max(std::abs(input), peak * 0.999965f);
    const float target = peak < 0.02f ? 1.0f : std::clamp(0.55f / peak, 0.5f, 2.0f);
    gain += (target - gain) * (target < gain ? 0.002f : 0.0002f);
    return input * gain;
}

int16_t Mixer::mix(float playback, float microphone) {
    const float sum = playback_.apply(playback) + microphone_.apply(microphone);
    const float ceiling = 0.96f / std::max(0.96f, std::abs(sum));
    limiter_ = std::min(ceiling, limiter_ + (1 - limiter_) * 0.0002f);
    return static_cast<int16_t>(std::lround(sum * limiter_ * 32767.0f));
}
} // namespace audio
