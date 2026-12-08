#pragma once

#include <windows.h>
#include <shellapi.h>

class TrayIcon {
  public:
    static constexpr UINT callback = WM_APP + 1;
    bool add(HWND owner, const wchar_t* tip);
    void remove();
    void update_tip(const wchar_t* tip);
    bool present() const { return present_; }
    UINT command(WPARAM wparam, LPARAM lparam, bool recording);
    ~TrayIcon();

  private:
    NOTIFYICONDATAW data_{};
    HICON audio_icon_ = nullptr;
    bool present_ = false, version4_ = false;
};
