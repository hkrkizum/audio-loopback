#include "capture.hpp"
#include "resource.h"
#include <commctrl.h>
#include <commdlg.h>
#include <process.h>

#include <array>
#include <iterator>
#include <optional>

namespace {
struct App {
    Recording recording;
    Devices playback, mic;
    HANDLE worker = nullptr;
    bool closing = false, stopping = false;
};

void status(HWND window, const wchar_t* text) { SetDlgItemTextW(window, IDC_STATUS, text); }
void alert(HWND window, const std::wstring& text) {
    MessageBoxW(window, text.c_str(), L"会議録音", MB_OK | MB_ICONWARNING);
}
void configure(HWND window, const App& app) {
    const bool ready = !app.playback.items.empty() && !app.mic.items.empty();
    for (int id : {IDC_PLAYBACK, IDC_MICROPHONE, IDC_REFRESH})
        EnableWindow(GetDlgItem(window, id), !app.worker);
    EnableWindow(GetDlgItem(window, IDC_TOGGLE), ready && !app.stopping);
    SetDlgItemTextW(window, IDC_TOGGLE, app.worker ? L"停止して保存(&S)" : L"録音を開始(&S)…");
}

std::wstring selected(HWND window, int id, const Devices& devices) {
    const auto index = SendDlgItemMessageW(window, id, CB_GETCURSEL, 0, 0);
    return index >= 0 && static_cast<size_t>(index) < devices.items.size() ? devices.items[index].id
                                                                           : L"";
}
void fill(HWND window, int id, const Devices& devices, const std::wstring& previous) {
    SendDlgItemMessageW(window, id, CB_RESETCONTENT, 0, 0);
    size_t index = devices.selected;
    for (size_t i = 0; i < devices.items.size(); ++i) {
        const auto& item = devices.items[i];
        SendDlgItemMessageW(window, id, CB_ADDSTRING, 0,
                            reinterpret_cast<LPARAM>(item.name.c_str()));
        if (item.id == previous)
            index = i;
    }
    if (!devices.items.empty())
        SendDlgItemMessageW(window, id, CB_SETCURSEL, index, 0);
}
void refresh(HWND window, App& app) {
    const auto playback = selected(window, IDC_PLAYBACK, app.playback);
    const auto mic = selected(window, IDC_MICROPHONE, app.mic);
    auto outputs = list_devices(true);
    auto inputs = list_devices(false);
    app.playback = std::move(outputs);
    app.mic = std::move(inputs);
    fill(window, IDC_PLAYBACK, app.playback, playback);
    fill(window, IDC_MICROPHONE, app.mic, mic);
    configure(window, app);
    status(window, app.playback.items.empty() || app.mic.items.empty() ? L"機器を接続して一覧を更新"
                                                                       : L"待機中");
}

std::optional<std::wstring> choose_file(HWND window) {
    SYSTEMTIME time{};
    GetLocalTime(&time);
    std::array<wchar_t, 32768> path{};
    swprintf(path.data(), path.size(), L"会議-%04u%02u%02u-%02u%02u%02u.wav", time.wYear,
             time.wMonth, time.wDay, time.wHour, time.wMinute, time.wSecond);
    OPENFILENAMEW dialog{};
    dialog.lStructSize = sizeof(dialog);
    dialog.hwndOwner = window;
    dialog.lpstrFilter = L"WAV 音声 (*.wav)\0*.wav\0";
    dialog.lpstrTitle = L"録音する WAV ファイルを指定";
    dialog.lpstrDefExt = L"wav";
    dialog.lpstrFile = path.data();
    dialog.nMaxFile = path.size();
    dialog.Flags = OFN_PATHMUSTEXIST | OFN_EXPLORER | OFN_NOCHANGEDIR;
    if (GetSaveFileNameW(&dialog))
        return path.data();
    if (CommDlgExtendedError())
        throw DeviceError{L"保存先の選択画面を開けません。"};
    return std::nullopt;
}

void start(HWND window, App& app) {
    auto path = choose_file(window);
    if (!path)
        return;
    auto& recording = app.recording;
    recording.path = *path;
    recording.playback = selected(window, IDC_PLAYBACK, app.playback);
    recording.microphone = selected(window, IDC_MICROPHONE, app.mic);
    recording.error.clear();
    recording.started = false;
    recording.seconds = recording.playback_level = recording.mic_level = 0;
    ResetEvent(recording.stop);
    app.worker =
        reinterpret_cast<HANDLE>(_beginthreadex(nullptr, 0, record_thread, &recording, 0, nullptr));
    if (!app.worker)
        throw DeviceError{L"録音処理を開始できません。"};
    SetDlgItemTextW(window, IDC_PATH, L"");
    SetDlgItemTextW(window, IDC_TIME, L"00:00:00");
    status(window, L"録音の準備中…");
    configure(window, app);
}

void stop(HWND window, App& app) {
    app.stopping = true;
    SetEvent(app.recording.stop);
    status(window, L"保存中…");
    configure(window, app);
}

void tick(HWND window, App& app) {
    if (!app.worker)
        return;
    auto& r = app.recording;
    const auto elapsed = r.seconds.load();
    wchar_t clock[32];
    swprintf(clock, std::size(clock), L"%02u:%02u:%02u", elapsed / 3600, elapsed / 60 % 60,
             elapsed % 60);
    SetDlgItemTextW(window, IDC_TIME, clock);
    const bool done = WaitForSingleObject(app.worker, 0) == WAIT_OBJECT_0;
    SendDlgItemMessageW(window, IDC_PLAY_LEVEL, PBM_SETPOS, done ? 0 : r.playback_level.load(), 0);
    SendDlgItemMessageW(window, IDC_MIC_LEVEL, PBM_SETPOS, done ? 0 : r.mic_level.load(), 0);
    if (!done) {
        if (r.started && !app.stopping)
            status(window, L"● 録音中");
        return;
    }
    CloseHandle(app.worker);
    app.worker = nullptr;
    app.stopping = false;
    if (r.started)
        SetDlgItemTextW(window, IDC_PATH, r.path.c_str());
    configure(window, app);
    if (r.error.empty())
        status(window, L"保存しました");
    else {
        status(window, r.started ? L"録音が中断されました" : L"録音を開始できません");
        alert(window, r.error);
    }
    if (app.closing)
        EndDialog(window, IDOK);
}

INT_PTR CALLBACK dialog_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    if (message == WM_INITDIALOG)
        SetWindowLongPtrW(window, DWLP_USER, lparam);
    auto* app = reinterpret_cast<App*>(GetWindowLongPtrW(window, DWLP_USER));
    if (!app)
        return FALSE;
    try {
        switch (message) {
        case WM_INITDIALOG:
            if (!SetTimer(window, 1, 100, nullptr)) {
                alert(window, L"録音画面を初期化できません。");
                EndDialog(window, IDCANCEL);
                return TRUE;
            }
            configure(window, *app);
            refresh(window, *app);
            return TRUE;
        case WM_TIMER:
            tick(window, *app);
            return TRUE;
        case WM_COMMAND:
            switch (LOWORD(wparam)) {
            case IDC_REFRESH:
                refresh(window, *app);
                return TRUE;
            case IDC_TOGGLE:
                if (app->worker)
                    stop(window, *app);
                else
                    start(window, *app);
                return TRUE;
            case IDCANCEL:
                SendMessageW(window, WM_CLOSE, 0, 0);
                return TRUE;
            default:
                return FALSE;
            }
        case WM_CLOSE:
            if (app->worker) {
                app->closing = true;
                stop(window, *app);
            } else
                EndDialog(window, IDOK);
            return TRUE;
        }
    } catch (const DeviceError& e) {
        alert(window, e.message);
    } catch (const std::exception& e) {
        alert(window, error_text(e));
    }
    return FALSE;
}
} // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
    const auto hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(hr)) {
        alert(nullptr, L"Windows の音声機能を初期化できません。");
        return 1;
    }
    INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_PROGRESS_CLASS | ICC_STANDARD_CLASSES};
    App app;
    app.recording.stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    INT_PTR result = -1;
    if (app.recording.stop && InitCommonControlsEx(&controls))
        result = DialogBoxParamW(instance, MAKEINTRESOURCEW(IDD_MAIN), nullptr, dialog_proc,
                                 reinterpret_cast<LPARAM>(&app));
    if (result == -1)
        alert(nullptr, L"録音画面を開けません。");
    if (app.worker) {
        SetEvent(app.recording.stop);
        WaitForSingleObject(app.worker, INFINITE);
        CloseHandle(app.worker);
    }
    if (app.recording.stop)
        CloseHandle(app.recording.stop);
    CoUninitialize();
    return result == -1 ? 1 : 0;
}
