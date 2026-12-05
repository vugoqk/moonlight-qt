#pragma once

#include "SDL_compat.h"

#include <qt_windows.h>
#include <optional>

class WinRelativeMouseCapture
{
public:
    static constexpr Uint32 DeviceId = static_cast<Uint32>(-3);

    WinRelativeMouseCapture() = default;
    ~WinRelativeMouseCapture();
    WinRelativeMouseCapture(const WinRelativeMouseCapture&) = delete;
    WinRelativeMouseCapture& operator=(const WinRelativeMouseCapture&) = delete;

    bool start(SDL_Window* sdl, HWND videoWindow);
    void stop();
    bool active() const { return m_window != nullptr; }

    void refreshBounds();
    void readMotion(HRAWINPUT input);

private:
    bool confineCursor(const RECT& bounds);

    HWND m_window = nullptr;
    Uint32 m_windowId = 0;
    RECT m_clipBounds {};
    RECT m_appliedClip {};
    RAWINPUTDEVICE m_previousDevice {};
    HANDLE m_absoluteDevice = nullptr;
    std::optional<POINT> m_lastAbsolutePosition;
};
