#pragma once
#include <cstdint>
#include <cstdio>

namespace audio {
// The caller owns the binary file and calls checkpoint before closing it.
class WavWriter {
  public:
    explicit WavWriter(std::FILE* file);
    void write(const int16_t* samples, size_t count);
    void checkpoint();

  private:
    std::FILE* file_;
    uint32_t bytes_ = 0;
};
} // namespace audio
