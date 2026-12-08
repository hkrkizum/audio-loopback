#include "wav.hpp"
#include "audio.hpp"
#include <array>
#include <bit>
#include <cstring>
#include <limits>
#include <stdexcept>

namespace audio {
namespace {
void io_check(bool ok) {
    if (!ok)
        throw std::runtime_error(
            "WAV を書き込めません。保存先の空き容量と接続を確認してください。");
}
void seek(std::FILE* file, int64_t position) {
#ifdef _WIN32
    io_check(_fseeki64(file, position, SEEK_SET) == 0);
#else
    io_check(fseeko(file, position, SEEK_SET) == 0);
#endif
}
} // namespace

WavWriter::WavWriter(std::FILE* file) : file_(file) { checkpoint(); }

void WavWriter::write(const int16_t* samples, size_t count) {
    constexpr auto max_bytes = std::numeric_limits<uint32_t>::max() - 36;
    if (count > (max_bytes - bytes_) / sizeof(int16_t))
        throw std::runtime_error(
            "WAV のサイズ上限に達しました。続きは新しいファイルに録音してください。");
    auto written = std::fwrite(samples, sizeof(int16_t), count, file_);
    bytes_ += static_cast<uint32_t>(written * sizeof(int16_t));
    io_check(written == count);
}

void WavWriter::checkpoint() {
    static_assert(std::endian::native == std::endian::little);
    std::array<uint8_t, 44> header{};
    std::memcpy(header.data(), "RIFF", 4);
    std::memcpy(header.data() + 8, "WAVEfmt ", 8);
    std::memcpy(header.data() + 36, "data", 4);
    auto field = [&](size_t offset, auto value) {
        std::memcpy(header.data() + offset, &value, sizeof(value));
    };
    field(4, uint32_t{36 + bytes_});
    field(16, uint32_t{16});
    field(20, uint16_t{1});
    field(22, uint16_t{1});
    field(24, uint32_t{sample_rate});
    field(28, uint32_t{sample_rate * 2});
    field(32, uint16_t{2});
    field(34, uint16_t{16});
    field(40, bytes_);
    seek(file_, 0);
    io_check(std::fwrite(header.data(), 1, header.size(), file_) == header.size());
    io_check(std::fflush(file_) == 0);
    seek(file_, 44LL + bytes_);
}
} // namespace audio
