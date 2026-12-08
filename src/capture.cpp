#include "capture.hpp"
#include "audio.hpp"
#include "wav.hpp"

#include <audioclient.h>
#include <mmdeviceapi.h>
#include <propsys.h>
#include <wrl/client.h>
#include <initguid.h>
#include <functiondiscoverykeys_devpkey.h>
#include <ks.h>
#include <ksmedia.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <fcntl.h>
#include <io.h>
#include <memory>
#include <limits>
#include <optional>
#include <share.h>
#include <sys/stat.h>

using Microsoft::WRL::ComPtr;
namespace {
void check(HRESULT hr, const wchar_t* operation) {
    if (SUCCEEDED(hr))
        return;
    wchar_t code[16]{}, detail[512]{};
    swprintf(code, std::size(code), L"0x%08lX", static_cast<unsigned long>(hr));
    FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, hr, 0,
                   detail, std::size(detail), nullptr);
    throw DeviceError{std::wstring(operation) + L" (" + code + L") " + detail};
}

ComPtr<IMMDeviceEnumerator> enumerator() {
    ComPtr<IMMDeviceEnumerator> devices;
    check(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                           IID_PPV_ARGS(devices.GetAddressOf())),
          L"デバイス一覧を取得できません");
    return devices;
}

struct TaskFree {
    void operator()(void* p) const { CoTaskMemFree(p); }
};

std::wstring endpoint_id(IMMDevice* device) {
    wchar_t* id = nullptr;
    check(device->GetId(&id), L"デバイス ID を取得できません");
    std::unique_ptr<wchar_t, TaskFree> owner(id);
    return id;
}

audio::Encoding encoding_of(const WAVEFORMATEX& f) {
    auto tag = f.wFormatTag;
    if (tag == WAVE_FORMAT_EXTENSIBLE &&
        f.cbSize >= sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX)) {
        const auto& ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE&>(f);
        if (ext.SubFormat == KSDATAFORMAT_SUBTYPE_PCM)
            tag = WAVE_FORMAT_PCM;
        if (ext.SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT)
            tag = WAVE_FORMAT_IEEE_FLOAT;
    }
    if (f.nSamplesPerSec && f.nChannels && f.nBlockAlign * 8 == f.nChannels * f.wBitsPerSample) {
        if (tag == WAVE_FORMAT_IEEE_FLOAT && f.wBitsPerSample == 32)
            return audio::Encoding::float32;
        if (tag == WAVE_FORMAT_PCM) {
            switch (f.wBitsPerSample) {
            case 8:
                return audio::Encoding::pcm8;
            case 16:
                return audio::Encoding::pcm16;
            case 24:
                return audio::Encoding::pcm24;
            case 32:
                return audio::Encoding::pcm32;
            }
        }
    }
    throw DeviceError{L"このデバイスの音声形式に対応していません。Windows のサウンド設定で PCM "
                      L"形式を選んでください。"};
}

// WASAPI reports QPC timestamps in 100 ns units regardless of counter frequency.
int64_t now_ticks() {
    static const auto frequency = [] {
        LARGE_INTEGER value;
        QueryPerformanceFrequency(&value);
        return value.QuadPart;
    }();
    LARGE_INTEGER counter;
    QueryPerformanceCounter(&counter);
    return counter.QuadPart / frequency * 10000000 +
           counter.QuadPart % frequency * 10000000 / frequency;
}
int64_t to_frames(int64_t ticks) { return std::llround(ticks * (audio::sample_rate / 10000000.0)); }

ComPtr<IAudioClient> open_client(IMMDeviceEnumerator* devices, const std::wstring& id) {
    ComPtr<IMMDevice> device;
    check(devices->GetDevice(id.c_str(), device.GetAddressOf()),
          L"選択したデバイスが見つかりません");
    ComPtr<IAudioClient> client;
    check(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                           reinterpret_cast<void**>(client.GetAddressOf())),
          L"音声デバイスを開けません");
    return client;
}

enum class Source { loopback, cable, microphone };
class Capture {
  public:
    Capture(IMMDeviceEnumerator* devices, const std::wstring& id, Source source)
        : client_(open_client(devices, id)), source_(source) {
        WAVEFORMATEX* format = nullptr;
        check(client_->GetMixFormat(&format), L"音声形式を取得できません");
        std::unique_ptr<WAVEFORMATEX, TaskFree> owner(format);
        encoding_ = encoding_of(*format);
        rate_ = format->nSamplesPerSec;
        channels_ = format->nChannels;
        // Use each endpoint's native mix format. Never modify an endpoint or a session volume.
        check(client_->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                  source == Source::loopback ? AUDCLNT_STREAMFLAGS_LOOPBACK : 0,
                                  1000000, 0, format, nullptr),
              source != Source::microphone
                  ? L"受信音声を共有モードで開けません"
                  : L"マイクを共有モードで開けません。マイクのアクセス許可を確認してください");
        check(client_->GetService(IID_PPV_ARGS(reader_.GetAddressOf())),
              L"録音入力を取得できません");
    }
    void start() { check(client_->Start(), L"音声入力を開始できません"); }
    void stop() { check(client_->Stop(), L"音声入力を停止できません"); }

    unsigned rate() const { return rate_; }
    unsigned meter = 0;
    bool packets = false, signal = false;
    template <class Consumer> void drain(int64_t origin, Consumer&& consume) {
        meter = meter * 95 / 100;

        for (;;) {
            UINT32 available = 0;
            check(reader_->GetNextPacketSize(&available), L"録音デバイスとの接続が切れました");
            if (!available)
                return;
            BYTE* data = nullptr;
            UINT32 frames = 0;
            DWORD flags = 0;
            UINT64 position = 0, qpc = 0;
            const auto hr = reader_->GetBuffer(&data, &frames, &flags, &position, &qpc);
            if (hr == AUDCLNT_S_BUFFER_EMPTY)
                return;
            check(hr, L"音声データを取得できません");
            const bool continuous =
                next_position_ == position && !(flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY);
            const auto duration = std::llround(frames * double(audio::sample_rate) / rate_);
            std::optional<int64_t> first;
            if (!(flags & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR) && qpc && qpc <= INT64_MAX)
                first = to_frames(static_cast<int64_t>(qpc) - origin);
            const auto timestamp =
                clock_.locate(first, to_frames(now_ticks() - origin), duration, continuous);
            next_position_ = position + frames;
            auto samples = flags & AUDCLNT_BUFFERFLAGS_SILENT
                               ? std::vector<float>(frames)
                               : audio::mono_frames(data, frames, channels_, encoding_,
                                                    source_ == Source::microphone);
            check(reader_->ReleaseBuffer(frames), L"録音バッファを解放できません");
            float peak = 0;
            for (float v : samples)
                peak = std::max(peak, std::abs(v));
            packets = true;
            signal |= peak > 1.0f / 32768;
            meter = std::max(meter, static_cast<unsigned>(100 * std::sqrt(peak)));
            consume(timestamp, rate_, std::move(samples), continuous);
        }
    }

  private:
    ComPtr<IAudioClient> client_;
    ComPtr<IAudioCaptureClient> reader_;
    audio::Encoding encoding_{};
    unsigned rate_{}, channels_{};
    std::optional<UINT64> next_position_;
    audio::PacketClock clock_;
    Source source_;
};

// Each render stream has its own queue and clock. The shared Windows audio engine
// converts this client format to the destination's mix format when needed.
class Render {
  public:
    Render(IMMDeviceEnumerator* devices, const std::wstring& id)
        : client_(open_client(devices, id)) {
        WAVEFORMATEX stereo{
            WAVE_FORMAT_IEEE_FLOAT, 2, audio::sample_rate, audio::sample_rate * 8, 8, 32, 0};
        check(client_->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                  AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                                      AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                                  400000, 0, &stereo, nullptr),
              L"転送先に音声を出力できません。選択した再生デバイスを確認してください");
        check(client_->GetBufferSize(&capacity_), L"出力バッファを確認できません");
        check(client_->GetService(IID_PPV_ARGS(writer_.GetAddressOf())),
              L"出力ストリームを開けません");
    }
    void start() { check(client_->Start(), L"音声転送を開始できません"); }
    void write(audio::LivePipe& source) {
        UINT32 padding = 0;
        check(client_->GetCurrentPadding(&padding), L"転送先との接続が切れました");
        const UINT32 target = std::min<UINT32>(capacity_, audio::sample_rate * 3 / 100);
        if (padding >= target)
            return;
        const auto frames = target - padding;
        BYTE* out = nullptr;
        check(writer_->GetBuffer(frames, &out), L"出力バッファを取得できません");
        source.render_stereo({reinterpret_cast<float*>(out), 2u * frames});
        check(writer_->ReleaseBuffer(frames, 0), L"音声を転送できません");
    }

  private:
    ComPtr<IAudioClient> client_;
    ComPtr<IAudioRenderClient> writer_;
    UINT32 capacity_{};
};

void meters(Recording& state, const Capture& playback, const Capture& mic) {
    state.playback_level = playback.meter;
    state.mic_level = mic.meter;
    state.mic_packets = mic.packets;
    state.mic_signal = mic.signal;
}

void route(Recording& state) {
    auto devices = enumerator();
    Capture meeting(devices.Get(), state.virtual_receive, Source::cable);
    Capture mic(devices.Get(), state.microphone, Source::microphone);
    Render headphones(devices.Get(), state.playback), uplink(devices.Get(), state.virtual_send);
    audio::LivePipe to_headphones(meeting.rate()), to_meet(mic.rate());
    const auto origin = now_ticks();
    meeting.start();
    mic.start();
    headphones.start();
    uplink.start();
    state.started = true;
    while (WaitForSingleObject(state.stop, 5) == WAIT_TIMEOUT) {
        auto transfer = [&](Capture& source, audio::LivePipe& pipe, Render& destination) {
            source.drain(origin,
                         [&](int64_t, unsigned, const auto& samples, bool) { pipe.push(samples); });
            destination.write(pipe);
        };
        transfer(meeting, to_headphones, headphones);
        transfer(mic, to_meet, uplink);
        meters(state, meeting, mic);
    }
}

using File = std::unique_ptr<FILE, decltype(&std::fclose)>;
File open_wav(const std::wstring& path) {
    int fd = _wsopen(path.c_str(), _O_WRONLY | _O_BINARY | _O_CREAT | _O_EXCL, _SH_DENYWR,
                     _S_IREAD | _S_IWRITE);
    if (fd < 0)
        throw DeviceError{errno == EEXIST
                              ? L"同名のファイルがあります。別の名前を指定してください。"
                              : L"ファイルを作成できません。保存先を確認してください。"};
    File file(_fdopen(fd, "wb"), &std::fclose);
    if (!file) {
        _close(fd);
        throw DeviceError{L"WAV ファイルを開けません。"};
    }
    return file;
}

void record(Recording& state) {
    auto devices = enumerator();
    const bool direct = state.virtual_receive.empty();
    Capture playback(devices.Get(), direct ? state.playback : state.virtual_receive,
                     direct ? Source::loopback : Source::cable);
    Capture mic(devices.Get(), state.microphone, Source::microphone);
    audio::Track playback_track, mic_track;
    audio::Mixer mixer;
    const auto origin = now_ticks();
    playback.start();
    mic.start();
    auto file = open_wav(state.path);
    audio::WavWriter wav(file.get());
    state.started = true;
    int64_t cursor = 0, checkpoint = 0;
    auto write_until = [&](int64_t end) {
        bool mic_in_block = false;
        std::array<int16_t, 1024> block;
        while (cursor < end) {
            const auto count = std::min<int64_t>(block.size(), end - cursor);
            for (int64_t i = 0; i < count; ++i, ++cursor) {
                const auto a = playback_track.sample(cursor), b = mic_track.sample(cursor);
                mic_in_block |= std::abs(b) > 1.0f / 32768;
                block[i] = mixer.mix(a, b);
            }
            wav.write(block.data(), count);
        }
        if (mic_in_block)
            state.mic_in_wav = true;
        state.seconds = static_cast<unsigned>(cursor / audio::sample_rate);
        if (cursor - checkpoint >= 5 * audio::sample_rate) {
            wav.checkpoint();
            checkpoint = cursor;
        }
    };
    auto collect = [&] {
        auto read = [&](Capture& source, audio::Track& track) {
            source.drain(origin, [&](int64_t first, unsigned rate, auto samples, bool continuous) {
                track.push(first, rate, std::move(samples), continuous);
            });
        };
        read(playback, playback_track);
        read(mic, mic_track);
        meters(state, playback, mic);
    };
    try {
        while (WaitForSingleObject(state.stop, 10) == WAIT_TIMEOUT) {
            collect();
            // Wait for both device buffers, including the timestamp of the next packet.
            write_until(to_frames(now_ticks() - origin) - audio::sample_rate / 5);
        }
        const auto end = to_frames(now_ticks() - origin);
        playback.stop();
        mic.stop();
        collect();
        write_until(end);
    } catch (...) {
        wav.checkpoint();
        throw;
    }
    wav.checkpoint();
}
} // namespace

Devices list_devices(bool playback) {
    auto devices = enumerator();
    const EDataFlow flow = playback ? eRender : eCapture;
    ComPtr<IMMDevice> communication;
    std::wstring preferred;
    if (SUCCEEDED(
            devices->GetDefaultAudioEndpoint(flow, eCommunications, communication.GetAddressOf())))
        preferred = endpoint_id(communication.Get());
    ComPtr<IMMDeviceCollection> collection;
    check(devices->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, collection.GetAddressOf()),
          L"デバイス一覧を取得できません");
    UINT count = 0;
    check(collection->GetCount(&count), L"デバイス数を取得できません");
    Devices result;
    for (UINT i = 0; i < count; ++i) {
        ComPtr<IMMDevice> device;
        check(collection->Item(i, device.GetAddressOf()), L"デバイス情報を取得できません");
        const auto id = endpoint_id(device.Get());
        std::wstring name = id, adapter;
        ComPtr<IPropertyStore> properties;
        if (SUCCEEDED(device->OpenPropertyStore(STGM_READ, properties.GetAddressOf()))) {
            auto property = [&](const PROPERTYKEY& key, std::wstring& text) {
                PROPVARIANT value{};
                if (SUCCEEDED(properties->GetValue(key, &value)) && value.vt == VT_LPWSTR &&
                    value.pwszVal)
                    text = value.pwszVal;
                PropVariantClear(&value);
            };
            property(PKEY_Device_FriendlyName, name);
            property(PKEY_DeviceInterface_FriendlyName, adapter);
        }
        if (id == preferred)
            result.selected = result.items.size();
        result.items.push_back({id, name, adapter});
    }
    return result;
}

std::wstring error_text(const std::exception& error) {
    const auto length = MultiByteToWideChar(CP_UTF8, 0, error.what(), -1, nullptr, 0);
    if (!length)
        return L"録音処理でエラーが発生しました。";
    std::wstring text(length, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, error.what(), -1, text.data(), length);
    text.pop_back();
    return text;
}

void Recording::reset() {
    error.clear();
    started = mic_packets = mic_signal = mic_in_wav = false;
    seconds = playback_level = mic_level = 0;
    ResetEvent(stop);
}

static unsigned run(void* data, void (*work)(Recording&)) {
    auto& state = *static_cast<Recording*>(data);
    const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    try {
        check(hr, L"録音スレッドを初期化できません");
        work(state);
    } catch (const DeviceError& e) {
        state.error = e.message;
    } catch (const std::exception& e) {
        state.error = error_text(e);
    }
    if (SUCCEEDED(hr))
        CoUninitialize();
    return 0;
}

unsigned __stdcall record_thread(void* data) { return run(data, record); }
unsigned __stdcall route_thread(void* data) { return run(data, route); }
