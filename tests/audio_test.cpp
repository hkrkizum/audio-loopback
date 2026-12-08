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
    test_timeline();
    test_mix();
    test_wav();
    std::cout << "Audio tests passed\n";
}
