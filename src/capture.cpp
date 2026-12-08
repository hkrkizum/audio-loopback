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

class Capture {
  public:
    Capture(IMMDeviceEnumerator* devices, const std::wstring& id, bool playback) {
        ComPtr<IMMDevice> device;
        check(devices->GetDevice(id.c_str(), device.GetAddressOf()),
              L"選択したデバイスが見つかりません");
        check(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                               reinterpret_cast<void**>(client_.GetAddressOf())),
              L"音声デバイスを開けません");
        WAVEFORMATEX* format = nullptr;
        check(client_->GetMixFormat(&format), L"音声形式を取得できません");
        std::unique_ptr<WAVEFORMATEX, TaskFree> owner(format);
        encoding_ = encoding_of(*format);
        rate_ = format->nSamplesPerSec;
        channels_ = format->nChannels;
        // Use each endpoint's native mix format. Never modify an endpoint or a session volume.
        check(client_->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                  playback ? AUDCLNT_STREAMFLAGS_LOOPBACK : 0, 1000000, 0, format,
                                  nullptr),
              playback ? L"再生音を共有モードで開けません"
                       : L"マイクを共有モードで開けません。マイクのアクセス許可を確認してください");
        check(client_->GetService(IID_PPV_ARGS(reader_.GetAddressOf())),
              L"録音入力を取得できません");
    }
    void start() { check(client_->Start(), L"音声入力を開始できません"); }
    void stop() { check(client_->Stop(), L"音声入力を停止できません"); }

    void drain(int64_t origin, audio::Track& track) {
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
            const auto duration = std::llround(frames * 10000000.0 / rate_);
            // With an invalid stamp, continue from the previous packet when possible.
            int64_t timestamp = static_cast<int64_t>(qpc);
            if ((flags & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR) || !qpc) {
                timestamp = continuous ? next_time_ : now_ticks() - duration;
            }
            next_position_ = position + frames;
            next_time_ = timestamp + duration;
            auto samples = flags & AUDCLNT_BUFFERFLAGS_SILENT
                               ? std::vector<float>(frames)
                               : audio::mono_frames(data, frames, channels_, encoding_);
            check(reader_->ReleaseBuffer(frames), L"録音バッファを解放できません");
            track.push(to_frames(timestamp - origin), rate_, std::move(samples), continuous);
        }
    }

  private:
    ComPtr<IAudioClient> client_;
    ComPtr<IAudioCaptureClient> reader_;
    audio::Encoding encoding_{};
    unsigned rate_{}, channels_{};
    std::optional<UINT64> next_position_;
    int64_t next_time_{};
};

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
    Capture playback(devices.Get(), state.playback, true),
        mic(devices.Get(), state.microphone, false);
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
        float peak_playback = 0, peak_mic = 0;
        std::array<int16_t, 1024> block;
        while (cursor < end) {
            const auto count = std::min<int64_t>(block.size(), end - cursor);
            for (int64_t i = 0; i < count; ++i, ++cursor) {
                const auto a = playback_track.sample(cursor), b = mic_track.sample(cursor);
                peak_playback = std::max(peak_playback, std::abs(a));
                peak_mic = std::max(peak_mic, std::abs(b));
                block[i] = mixer.mix(a, b);
            }
            wav.write(block.data(), count);
        }
        auto update_meter = [](auto& meter, float peak) {
            // Perceptual scale; decay after the GUI has time to display a short peak.
            const unsigned level = static_cast<unsigned>(100 * std::sqrt(peak));
            meter = std::max(level, meter.load() * 95 / 100);
        };
        update_meter(state.playback_level, peak_playback);
        update_meter(state.mic_level, peak_mic);
        state.seconds = static_cast<unsigned>(cursor / audio::sample_rate);
        if (cursor - checkpoint >= 5 * audio::sample_rate) {
            wav.checkpoint();
            checkpoint = cursor;
        }
    };
    try {
        while (WaitForSingleObject(state.stop, 10) == WAIT_TIMEOUT) {
            playback.drain(origin, playback_track);
            mic.drain(origin, mic_track);
            // Wait for both device buffers, including the timestamp of the next packet.
            write_until(to_frames(now_ticks() - origin) - audio::sample_rate / 5);
        }
        const auto end = to_frames(now_ticks() - origin);
        playback.stop();
        mic.stop();
        playback.drain(origin, playback_track);
        mic.drain(origin, mic_track);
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
        std::wstring name = id;
        ComPtr<IPropertyStore> properties;
        PROPVARIANT value{};
        if (SUCCEEDED(device->OpenPropertyStore(STGM_READ, properties.GetAddressOf())) &&
            SUCCEEDED(properties->GetValue(PKEY_Device_FriendlyName, &value)) &&
            value.vt == VT_LPWSTR)
            name = value.pwszVal;
        PropVariantClear(&value);
        if (id == preferred)
            result.selected = result.items.size();
        result.items.push_back({id, name});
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

unsigned __stdcall record_thread(void* data) {
    auto& state = *static_cast<Recording*>(data);
    const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    try {
        check(hr, L"録音スレッドを初期化できません");
        record(state);
    } catch (const DeviceError& e) {
        state.error = e.message;
    } catch (const std::exception& e) {
        state.error = error_text(e);
    }
    if (SUCCEEDED(hr))
        CoUninitialize();
    return 0;
}
