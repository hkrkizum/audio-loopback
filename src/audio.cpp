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
                               Encoding encoding, bool microphone) {
    std::vector<float> output(frames);
    const bool check_phase = microphone && channels > 1;
    std::vector<double> energy(check_phase ? channels : 0);
    const auto* start = data;
    double mixed_energy = 0;
    for (float& sample : output) {
        for (unsigned ch = 0; ch < channels; ++ch) {
            const float v = decode(data, encoding);
            sample += v;
            if (check_phase)
                energy[ch] += v * v;
        }
        sample /= channels;
        mixed_energy += sample * sample;
    }
    if (check_phase) {
        const auto peak = *std::max_element(energy.begin(), energy.end());
        if (mixed_energy < peak * 0.0625) {
            // Severe cancellation or many unused inputs. Prefer the first strong channel
            // so near-equal opposite-polarity channels do not alternate every packet.
            const auto ch = std::find_if(energy.begin(), energy.end(),
                                         [peak](double e) { return e >= peak * 0.8; }) -
                            energy.begin();
            const auto stride = (data - start) / frames;
            data = start + ch * (stride / channels);
            for (size_t i = 0; i < frames; ++i) {
                auto* value = data + i * stride;
                output[i] = decode(value, encoding);
            }
        }
    }
    return output;
}

int64_t PacketClock::locate(std::optional<int64_t> device, int64_t arrival, int64_t duration,
                            bool continuous) {
    // The recorder holds back 200 ms. A stale driver stamp would otherwise discard
    // an entire source; a far-future stamp would leave its packets queued indefinitely.
    const auto plausible = [&](int64_t t) {
        return t >= arrival - sample_rate * 3 / 20 && t <= arrival + sample_rate / 100;
    };
    int64_t first = arrival - duration;
    if (device && plausible(*device) && (!last_ || *device > *last_))
        first = *device;
    else if (continuous && last_ && plausible(next_))
        first = next_;
    last_ = first;
    next_ = first + duration;
    return first;
}

void LivePipe::push(std::span<const float> samples) {
    const size_t limit = std::max<size_t>(2, rate_ / 10);
    if (samples.size() > limit)
        samples = samples.last(limit);
    const size_t keep = limit - samples.size();
    while (queue_.size() > keep)
        queue_.pop_front();
    queue_.insert(queue_.end(), samples.begin(), samples.end());
}

void LivePipe::render_stereo(std::span<float> output) {
    const auto target = std::max<size_t>(2, rate_ / 40);
    if (queue_.size() >= target)
        primed_ = true;
    // Keep the two hardware clocks independent. Correct drift gradually and
    // bound queued latency if the endpoint stalls.
    const double error = (double(queue_.size()) - target) / rate_;
    const double step =
        (double(rate_) / sample_rate) * (1 + std::clamp(error * 0.1, -0.005, 0.005));
    for (size_t i = 0; i + 1 < output.size(); i += 2) {
        float value = 0;
        if (primed_ && queue_.size() >= 2) {
            value = std::lerp(queue_[0], queue_[1], static_cast<float>(phase_));
            phase_ += step;
            const auto consume = std::min(queue_.size(), static_cast<size_t>(phase_));
            for (size_t j = 0; j < consume; ++j)
                queue_.pop_front();
            phase_ -= std::floor(phase_);
        } else {
            primed_ = false;
            phase_ = 0;
        }
        output[i] = output[i + 1] = value;
    }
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
