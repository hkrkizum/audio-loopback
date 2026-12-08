#include "audio.hpp"
#include "wav.hpp"

#include <array>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <limits>

using namespace audio;

void near(float actual, float expected) { assert(std::abs(actual - expected) < 0.001f); }

void test_formats() {
    const uint8_t stereo[] = {0, 0x40, 0, 0xc0, 0, 0x40, 0, 0};
    auto mono = mono_frames(stereo, 2, 2, Encoding::pcm16);
    near(mono[0], 0);
    near(mono[1], 0.25);
    const uint8_t packed[] = {0, 0, 0x80, 0, 0, 0x40};
    mono = mono_frames(packed, 2, 1, Encoding::pcm24);
    near(mono[0], -1);
    near(mono[1], 0.5);
    const uint8_t padded[] = {0, 0, 0, 0xc0};
    near(mono_frames(padded, 1, 1, Encoding::pcm32)[0], -0.5);
    const uint8_t unsigned_pcm[] = {0, 128};
    near(mono_frames(unsigned_pcm, 1, 2, Encoding::pcm8)[0], -0.5);
    const float samples[] = {std::numeric_limits<float>::quiet_NaN(), 0.5};
    mono = mono_frames(reinterpret_cast<const uint8_t*>(samples), 2, 1, Encoding::float32);
    near(mono[0], 0);
    near(mono[1], 0.5);
}

void test_microphone() {
    // A two-channel interface can supply one voice with opposite polarity on the inputs.
    const float opposing[] = {0.4f, -0.4f, -0.3f, 0.3f};
    auto bytes = reinterpret_cast<const uint8_t*>(opposing);
    auto mic = mono_frames(bytes, 2, 2, Encoding::float32, true);
    near(mic[0], 0.4);
    near(mic[1], -0.3);
    near(mono_frames(bytes, 2, 2, Encoding::float32)[0], 0);

    PacketClock clock;
    // Nonzero but stale or future device stamps must not discard mic packets from the WAV.
    const auto start = clock.locate(-1000000, 480, 480, false);
    assert(start == 0);
    assert(clock.locate(999999999, 960, 480, true) == 480);
    assert(clock.locate(980, 1450, 480, true) == 980);
    assert(clock.locate(980, 1930, 480, true) == 1460); // repeated stamp
    assert(clock.locate(std::nullopt, 50000, 480, false) == 49520);
}

void test_live_audio() {
    LivePipe mic(24000), meeting(48000);
    std::array<float, 480 * 2> speaker{}, uplink{};
    for (int i = 0; i < 8; ++i) {
        mic.push(std::vector<float>(240, 0.4f));
        meeting.push(std::vector<float>(480, -0.3f));
        mic.render_stereo(uplink);
        meeting.render_stereo(speaker);
    }
    for (float v : speaker)
        near(v, -0.3);
    for (float v : uplink)
        near(v, 0.4);
    for (int i = 0; i < 20; ++i)
        mic.render_stereo(uplink);
    for (float v : uplink)
        near(v, 0);
    mic.push(std::vector<float>(24000, 0.7f));
    assert(mic.queued() <= 2400);
    mic.render_stereo(uplink);
    near(uplink[0], 0.7);
}

void test_timeline() {
    Track headphones, mic;
    headphones.push(480, 24000, {0, 1}, false);
    headphones.push(484, 24000, {0, 0}, true);
    mic.push(0, 44100, std::vector<float>(441, 0.25f), false);
    near(mic.sample(479), 0.25);
    near(mic.sample(480), 0);
    near(headphones.sample(479), 0);
    near(headphones.sample(480), 0);
    near(headphones.sample(481), 0.5);
    near(headphones.sample(482), 1);
    near(headphones.sample(483), 0.5);
    near(headphones.sample(6000), 0);
    // A hardware clock runs 100 ppm slow. Both sources must still meet on the wall clock.
    Track slow;
    for (int packet = 0; packet < 2000; ++packet) {
        const auto start = std::llround(packet * 480.048);
        slow.push(start, 48000, std::vector<float>(480, 0.4f), true);
        if (packet > 0)
            near(slow.sample(start - 1), 0.4);
    }
    slow.push(2000 * 481, 48000, {0.8f}, false);
    near(slow.sample(2000 * 481 - 1), 0);
    near(slow.sample(2000 * 481), 0.8);
}

void test_mix() {
    Mixer mixer;
    assert(mixer.mix(0, 0) == 0);
    const auto first = mixer.mix(0.05f, 0);
    int16_t quiet = 0;
    for (int i = 0; i < 2 * sample_rate; ++i)
        quiet = mixer.mix(0.05f, 0);
    assert(quiet > first * 1.5);
    for (int i = 0; i < sample_rate; ++i) {
        const auto positive = mixer.mix(1, 1);
        const auto negative = mixer.mix(-1, -1);
        assert(positive > 0 && positive < 32767);
        assert(negative < 0 && negative > -32768);
    }
    Mixer together, alone;
    assert(together.mix(0.1f, 0.1f) > alone.mix(0.1f, 0));
}

void test_wav() {
    FILE* file = std::tmpfile();
    assert(file);
    WavWriter writer(file);
    const int16_t pcm[] = {-32768, 0, 32767};
    writer.write(pcm, 2);
    writer.checkpoint();
    writer.write(pcm + 2, 1);
    writer.checkpoint();
    std::rewind(file);
    std::array<uint8_t, 50> bytes{};
    assert(std::fread(bytes.data(), 1, bytes.size(), file) == 50);
    assert(std::fgetc(file) == EOF);
    assert(std::memcmp(bytes.data(), "RIFF", 4) == 0 && bytes[4] == 42);
    assert(std::memcmp(bytes.data() + 8, "WAVEfmt ", 8) == 0);
    assert(bytes[16] == 16 && bytes[20] == 1 && bytes[22] == 1);
    assert(bytes[24] == 0x80 && bytes[25] == 0xbb && bytes[34] == 16);
    assert(std::memcmp(bytes.data() + 36, "data", 4) == 0 && bytes[40] == 6);
    assert(bytes[44] == 0 && bytes[45] == 128 && bytes[48] == 255 && bytes[49] == 127);
    std::fclose(file);
}

int main() {
    test_formats();
    test_microphone();
    test_live_audio();
    test_timeline();
    test_mix();
    test_wav();
    std::cout << "Audio tests passed\n";
}
