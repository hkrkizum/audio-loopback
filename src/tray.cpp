#include "tray.hpp"
#include "resource.h"
#include <cwchar>
#include <iterator>
#include <windowsx.h>

bool TrayIcon::add(HWND owner, const wchar_t* tip) {
    if (present_)
        return true;
    if (!audio_icon_) {
        SHSTOCKICONINFO stock{};
        stock.cbSize = sizeof(stock);
        if (SUCCEEDED(SHGetStockIconInfo(SIID_AUDIOFILES, SHGSI_ICON | SHGSI_SMALLICON, &stock)))
            audio_icon_ = stock.hIcon;
    }
    data_.cbSize = sizeof(data_);
    data_.hWnd = owner;
    data_.uID = 1;
    data_.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP;
    data_.uCallbackMessage = callback;
    data_.hIcon = audio_icon_ ? audio_icon_ : LoadIconW(nullptr, IDI_APPLICATION);
    lstrcpynW(data_.szTip, tip, std::size(data_.szTip));
    present_ = Shell_NotifyIconW(NIM_ADD, &data_) != FALSE;
    if (present_) {
        data_.uVersion = NOTIFYICON_VERSION_4;
        version4_ = Shell_NotifyIconW(NIM_SETVERSION, &data_) != FALSE;
    }
    return present_;
}

void TrayIcon::remove() {
    if (present_) {
        Shell_NotifyIconW(NIM_DELETE, &data_);
        present_ = false;
    }
}

TrayIcon::~TrayIcon() {
    remove();
    if (audio_icon_)
        DestroyIcon(audio_icon_);
}

void TrayIcon::update_tip(const wchar_t* tip) {
    if (present_ && std::wcscmp(data_.szTip, tip) != 0) {
        auto change = data_;
        change.uFlags = NIF_TIP | NIF_SHOWTIP;
        lstrcpynW(change.szTip, tip, std::size(change.szTip));
        if (Shell_NotifyIconW(NIM_MODIFY, &change))
            data_ = change;
    }
}

UINT TrayIcon::command(WPARAM wparam, LPARAM lparam, bool recording) {
    if (!present_)
        return 0;
    const UINT event = LOWORD(lparam);
    if (event == WM_LBUTTONUP || event == NIN_SELECT || event == NIN_KEYSELECT)
        return ID_TRAY_OPEN;
    if (event != (version4_ ? WM_CONTEXTMENU : WM_RBUTTONUP))
        return 0;

    POINT point{GET_X_LPARAM(wparam), GET_Y_LPARAM(wparam)};
    if (!version4_ || (point.x == -1 && point.y == -1))
        GetCursorPos(&point);
    HMENU menu = CreatePopupMenu();
    if (!menu)
        return ID_TRAY_OPEN;
    AppendMenuW(menu, MF_STRING, ID_TRAY_OPEN, L"録音画面を開く(&O)");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, IDC_EXIT, recording ? L"録音を保存して終了(&X)" : L"終了(&X)");
    SetMenuDefaultItem(menu, ID_TRAY_OPEN, FALSE);
    SetForegroundWindow(data_.hWnd);
    const UINT choice = TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY,
                                         point.x, point.y, data_.hWnd, nullptr);
    DestroyMenu(menu);
    PostMessageW(data_.hWnd, WM_NULL, 0, 0);
    if (!choice)
        Shell_NotifyIconW(NIM_SETFOCUS, &data_);
    return choice;
}
