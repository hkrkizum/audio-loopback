#pragma once
#include <windows.h>

#include <atomic>
#include <stdexcept>
#include <string>
#include <vector>

struct Endpoint {
    std::wstring id, name;
};

struct Devices {
    std::vector<Endpoint> items;
    size_t selected = 0;
};

struct DeviceError {
    std::wstring message;
};

Devices list_devices(bool playback);
std::wstring error_text(const std::exception& error);

struct Recording {
    std::wstring playback, microphone, path;
    HANDLE stop = nullptr;
    std::atomic<bool> started{false};
    std::atomic<unsigned> seconds{0}, playback_level{0}, mic_level{0};
    // Written by the capture thread, read after its handle signals completion.
    std::wstring error;
};

unsigned __stdcall record_thread(void* data);
