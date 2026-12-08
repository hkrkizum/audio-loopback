#include "capture.hpp"
#include "resource.h"
#include "tray.hpp"
#include <commctrl.h>
#include <commdlg.h>
#include <process.h>

#include <array>
#include <iterator>
#include <algorithm>
#include <cwctype>
#include <optional>

namespace {
struct App {
    Recording recording, routing;
    TrayIcon tray;
    UINT taskbar_created = RegisterWindowMessageW(L"TaskbarCreated");
    Devices playback, mic;
    HANDLE worker = nullptr, router = nullptr;
    bool closing = false, stopping = false, route_stopping = false;
};

void status(HWND window, const wchar_t* text) { SetDlgItemTextW(window, IDC_STATUS, text); }
const wchar_t* tray_tip(const App& app) {
    if (app.stopping)
        return L"会議録音 — 保存中";
    if (app.worker)
        return app.recording.started ? L"会議録音 — 録音中" : L"会議録音 — 録音の準備中";
    if (app.router)
        return L"会議録音 — 通話経路を転送中";
    return L"会議録音 — 待機中";
}
void restore(HWND window, App& app) {
    ShowWindow(window, IsIconic(window) ? SW_RESTORE : SW_SHOW);
    SetForegroundWindow(window);
    app.tray.remove();
}
void alert(HWND window, const std::wstring& text) {
    if (window) {
        auto* app = reinterpret_cast<App*>(GetWindowLongPtrW(window, DWLP_USER));
        if (app && app->tray.present())
            restore(window, *app);
    }
    MessageBoxW(window, text.c_str(), L"会議録音", MB_OK | MB_ICONWARNING);
}
bool virtual_mode(HWND window) { return IsDlgButtonChecked(window, IDC_VIRTUAL) == BST_CHECKED; }
void configure(HWND window, const App& app) {
    const bool ready = !app.playback.items.empty() && !app.mic.items.empty();
    const bool idle = !app.worker && !app.router;
    for (int id : {IDC_PLAYBACK, IDC_MICROPHONE, IDC_REFRESH, IDC_VIRTUAL})
        EnableWindow(GetDlgItem(window, id), idle);
    for (int id : {IDC_RECEIVE, IDC_SEND})
        EnableWindow(GetDlgItem(window, id), idle && virtual_mode(window));
    EnableWindow(GetDlgItem(window, IDC_ROUTE),
                 ready && virtual_mode(window) && !app.worker && !app.route_stopping);
    EnableWindow(GetDlgItem(window, IDC_TOGGLE),
                 ready && !app.stopping && !app.route_stopping &&
                     (!virtual_mode(window) || app.routing.started));
    SetDlgItemTextW(window, IDC_TOGGLE, app.worker ? L"停止して保存(&S)" : L"録音を開始(&S)…");
    SetDlgItemTextW(window, IDC_ROUTE, app.router ? L"通話経路を停止(&T)" : L"通話経路を開始(&T)");
}

const Endpoint* selected(HWND window, int id, const Devices& devices) {
    const auto index = SendDlgItemMessageW(window, id, CB_GETCURSEL, 0, 0);
    return index >= 0 && static_cast<size_t>(index) < devices.items.size() ? &devices.items[index]
                                                                           : nullptr;
}

std::wstring lowercase(std::wstring value) {
    std::transform(value.begin(), value.end(), value.begin(),
                   [](wchar_t ch) { return std::towlower(ch); });
    return value;
}
// Identify the common VB-CABLE pairs, including endpoints renamed in Windows.
wchar_t cable(const Endpoint& device) {
    const auto name = lowercase(device.name), adapter = lowercase(device.adapter);
    for (wchar_t letter : std::wstring(L"abcd")) {
        if (adapter == std::wstring(L"vb-audio cable ") + letter ||
            name.find(std::wstring(L"cable-") + letter + L" ") != std::wstring::npos ||
            name.find(std::wstring(L"(vb-audio cable ") + letter + L")") != std::wstring::npos)
            return letter;
    }
    if (adapter == L"vb-audio virtual cable" ||
        name.find(L"(vb-audio virtual cable)") != std::wstring::npos)
        return L'v';
    return 0;
}

void fill(HWND window, int id, const Devices& devices, const Endpoint* previous,
          wchar_t preferred = 0) {
    SendDlgItemMessageW(window, id, CB_RESETCONTENT, 0, 0);
    int index = -1;
    if (!preferred && !devices.items.empty())
        index = static_cast<int>(devices.selected);
    for (size_t i = 0; i < devices.items.size(); ++i) {
        const auto& item = devices.items[i];
        SendDlgItemMessageW(window, id, CB_ADDSTRING, 0,
                            reinterpret_cast<LPARAM>(item.name.c_str()));
        if (preferred && index < 0 && cable(item) == preferred)
            index = static_cast<int>(i);
        if (previous && item.id == previous->id)
            index = static_cast<int>(i);
    }
    SendDlgItemMessageW(window, id, CB_SETCURSEL, index, 0);
}
void refresh(HWND window, App& app) {
    auto outputs = list_devices(true), inputs = list_devices(false);
    fill(window, IDC_PLAYBACK, outputs, selected(window, IDC_PLAYBACK, app.playback));
    fill(window, IDC_MICROPHONE, inputs, selected(window, IDC_MICROPHONE, app.mic));
    fill(window, IDC_RECEIVE, inputs, selected(window, IDC_RECEIVE, app.mic), L'a');
    fill(window, IDC_SEND, outputs, selected(window, IDC_SEND, app.playback), L'b');
    app.playback = std::move(outputs);
    app.mic = std::move(inputs);
    configure(window, app);
    status(window, app.playback.items.empty() || app.mic.items.empty() ? L"機器を接続して一覧を更新"
                                                                       : L"待機中");
}
void select_inputs(HWND window, App& app, Recording& session) {
    auto* playback = selected(window, IDC_PLAYBACK, app.playback);
    auto* mic = selected(window, IDC_MICROPHONE, app.mic);
    if (!playback || !mic)
        throw DeviceError{L"イヤホンと実際に使うマイクを選んでください。"};
    session.playback = playback->id;
    session.microphone = mic->id;
    session.virtual_receive.clear();
    session.virtual_send.clear();
    if (!virtual_mode(window))
        return;
    auto* receive = selected(window, IDC_RECEIVE, app.mic);
    auto* send = selected(window, IDC_SEND, app.playback);
    if (!receive || !send)
        throw DeviceError{L"独立した仮想ケーブルを 2 "
                          L"本用意し、会議から受信する端子とマイクを送る端子を選んでください。"};
    if (mic->id == receive->id || playback->id == send->id || cable(*mic) || cable(*playback))
        throw DeviceError{L"上の 2 欄で実際のイヤホンとマイクを選んでください。"};
    if (cable(*receive) && cable(*receive) == cable(*send))
        throw DeviceError{L"受信と送信には別々の仮想ケーブルを選んでください。同じケーブルを使うと"
                          L"相手の声が会議に戻ります。"};
    session.virtual_receive = receive->id;
    session.virtual_send = send->id;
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

void start_route(HWND window, App& app) {
    select_inputs(window, app, app.routing);
    app.routing.reset();
    app.router = reinterpret_cast<HANDLE>(
        _beginthreadex(nullptr, 0, route_thread, &app.routing, 0, nullptr));
    if (!app.router)
        throw DeviceError{L"通話経路を開始できません。"};
    status(window, L"通話経路の準備中…");
    configure(window, app);
}

void start(HWND window, App& app) {
    auto path = choose_file(window);
    if (!path ||
        (virtual_mode(window) && (!app.router || !app.routing.started || app.route_stopping)))
        return;
    auto& recording = app.recording;
    select_inputs(window, app, recording);
    recording.path = *path;
    recording.reset();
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

void stop_route(HWND window, App& app) {
    app.route_stopping = true;
    SetEvent(app.routing.stop);
    configure(window, app);
}

void exit_app(HWND window, App& app) {
    if (app.closing)
        return;
    app.closing = true;
    if (!app.worker && !app.router) {
        EndDialog(window, IDOK);
        return;
    }
    restore(window, app);
    if (app.worker)
        stop(window, app);
    if (app.router)
        stop_route(window, app);
}

void tick(HWND window, App& app) {
    if (!app.worker && !app.router)
        return;
    if (app.router && WaitForSingleObject(app.router, 0) == WAIT_OBJECT_0) {
        CloseHandle(app.router);
        app.router = nullptr;
        app.route_stopping = false;
        app.routing.started = false;
        if (app.worker && !app.stopping)
            stop(window, app);
        status(window, L"通話経路を停止しました");
        SetDlgItemTextW(window, IDC_MIC_INFO, L"");
        configure(window, app);
        if (!app.routing.error.empty())
            alert(window, app.routing.error);
    }
    auto& r = app.recording;
    auto& source = app.worker ? r : app.routing;
    const auto play_level = app.worker || app.router ? source.playback_level.load() : 0;
    const auto mic_level = app.worker || app.router ? source.mic_level.load() : 0;
    SendDlgItemMessageW(window, IDC_PLAY_LEVEL, PBM_SETPOS, play_level, 0);
    SendDlgItemMessageW(window, IDC_MIC_LEVEL, PBM_SETPOS, mic_level, 0);
    if (source.started) {
        const wchar_t* mic_info =
            !source.mic_packets ? L"マイク：デバイスからのパケット待ち"
            : !source.mic_signal
                ? L"マイク：入力は無音です。機器・ミュート・入力音量を確認してください"
            : app.worker && !r.mic_in_wav ? L"マイク：信号あり・録音への反映待ち"
                                          : L"マイク：信号を検出";
        SetDlgItemTextW(window, IDC_MIC_INFO, mic_info);
    }
    if (app.router && app.routing.started && !app.worker && !app.route_stopping) {
        status(window, L"通話経路を転送中");
        EnableWindow(GetDlgItem(window, IDC_TOGGLE), TRUE);
    }
    if (app.worker) {
        const auto elapsed = r.seconds.load();
        wchar_t clock[32];
        swprintf(clock, std::size(clock), L"%02u:%02u:%02u", elapsed / 3600, elapsed / 60 % 60,
                 elapsed % 60);
        SetDlgItemTextW(window, IDC_TIME, clock);
        if (WaitForSingleObject(app.worker, 0) != WAIT_OBJECT_0) {
            if (r.started && !app.stopping)
                status(window, L"● 録音中");
        } else {
            CloseHandle(app.worker);
            app.worker = nullptr;
            app.stopping = false;
            if (r.started)
                SetDlgItemTextW(window, IDC_PATH, r.path.c_str());
            if (!app.router) {
                SendDlgItemMessageW(window, IDC_PLAY_LEVEL, PBM_SETPOS, 0, 0);
                SendDlgItemMessageW(window, IDC_MIC_LEVEL, PBM_SETPOS, 0, 0);
            }
            configure(window, app);
            if (r.error.empty()) {
                status(window, L"保存しました");
                if (!r.mic_in_wav)
                    alert(window, !r.mic_packets
                                      ? L"マイクのパケットが届かないまま録音が終了しました。"
                                  : !r.mic_signal ? L"マイク入力は録音中ずっと無音でした。Windows "
                                                    L"の入力テストで同じ機器を確認してください。"
                                                  : L"入力信号を検出しましたが、録音区間にマイク音"
                                                    L"声が入りませんでした。");
            } else {
                status(window, r.started ? L"録音が中断されました" : L"録音を開始できません");
                alert(window, r.error);
            }
        }
    }
    if (app.closing && !app.router && !app.worker)
        EndDialog(window, IDOK);
}

INT_PTR CALLBACK dialog_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    if (message == WM_INITDIALOG)
        SetWindowLongPtrW(window, DWLP_USER, lparam);
    auto* app = reinterpret_cast<App*>(GetWindowLongPtrW(window, DWLP_USER));
    if (!app)
        return FALSE;
    try {
        if (app->taskbar_created && message == app->taskbar_created && app->tray.present()) {
            app->tray.remove();
            if (!app->tray.add(window, tray_tip(*app)))
                restore(window, *app);
            return TRUE;
        }
        switch (message) {
        case TrayIcon::callback:
            switch (app->tray.command(wparam, lparam, app->worker != nullptr)) {
            case ID_TRAY_OPEN:
                restore(window, *app);
                break;
            case IDC_EXIT:
                exit_app(window, *app);
                break;
            }
            return TRUE;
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
            app->tray.update_tip(tray_tip(*app));
            return TRUE;
        case WM_COMMAND:
            if (app->closing)
                return TRUE;
            switch (LOWORD(wparam)) {
            case IDC_VIRTUAL:
                configure(window, *app);
                return TRUE;
            case IDC_ROUTE:
                if (app->router)
                    stop_route(window, *app);
                else
                    start_route(window, *app);
                return TRUE;
            case IDC_REFRESH:
                refresh(window, *app);
                return TRUE;
            case IDC_TOGGLE:
                if (app->worker)
                    stop(window, *app);
                else
                    start(window, *app);
                return TRUE;
            case IDC_EXIT:
                exit_app(window, *app);
                return TRUE;
            case IDCANCEL:
                SendMessageW(window, WM_CLOSE, 0, 0);
                return TRUE;
            default:
                return FALSE;
            }
        case WM_CLOSE:
            if (!app->closing) {
                if (app->tray.add(window, tray_tip(*app)))
                    ShowWindow(window, SW_HIDE);
                else
                    status(window, L"トレイを利用できません");
            }
            return TRUE;
        case WM_DESTROY:
            app->tray.remove();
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
    app.routing.stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    INT_PTR result = -1;
    if (app.routing.stop && app.recording.stop && InitCommonControlsEx(&controls))
        result = DialogBoxParamW(instance, MAKEINTRESOURCEW(IDD_MAIN), nullptr, dialog_proc,
                                 reinterpret_cast<LPARAM>(&app));
    if (result == -1)
        alert(nullptr, L"録音画面を開けません。");
    if (app.worker) {
        SetEvent(app.recording.stop);
        WaitForSingleObject(app.worker, INFINITE);
        CloseHandle(app.worker);
    }
    if (app.router) {
        SetEvent(app.routing.stop);
        WaitForSingleObject(app.router, INFINITE);
        CloseHandle(app.router);
    }
    if (app.routing.stop)
        CloseHandle(app.routing.stop);
    if (app.recording.stop)
        CloseHandle(app.recording.stop);
    CoUninitialize();
    return result == -1 ? 1 : 0;
}
