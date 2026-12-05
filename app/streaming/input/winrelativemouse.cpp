#include "winrelativemouse.h"

#include <vector>

namespace {

constexpr USHORT GenericDesktop = 0x01;
constexpr USHORT Mouse = 0x02;

RECT clientBoundsOnScreen(HWND window)
{
    RECT bounds {};
    if (GetClientRect(window, &bounds)) {
        MapWindowPoints(window, nullptr, reinterpret_cast<POINT*>(&bounds), 2);
    }
    return bounds;
}

RAWINPUTDEVICE previousMouseRegistration()
{
    UINT count = 0;
    if (GetRegisteredRawInputDevices(nullptr, &count, sizeof(RAWINPUTDEVICE)) == 0 && count != 0) {
        std::vector<RAWINPUTDEVICE> devices(count);
        const auto filled = GetRegisteredRawInputDevices(devices.data(), &count, sizeof(RAWINPUTDEVICE));
        if (filled != static_cast<UINT>(-1)) {
            for (UINT i = 0; i < filled; ++i) {
                if (devices[i].usUsagePage == GenericDesktop && devices[i].usUsage == Mouse) {
                    return devices[i];
                }
            }
        }
    }
    return {GenericDesktop, Mouse, RIDEV_REMOVE, nullptr};
}

}

WinRelativeMouseCapture::~WinRelativeMouseCapture()
{
    stop();
}

bool WinRelativeMouseCapture::start(SDL_Window* sdl, HWND videoWindow)
{
    if (active()) return true;
    if (GetFocus() != videoWindow || !IsWindowVisible(videoWindow) ||
        GetForegroundWindow() != GetAncestor(videoWindow, GA_ROOT)) {
        return false;
    }

    const RECT bounds = clientBoundsOnScreen(videoWindow);
    if (IsRectEmpty(&bounds)) return false;

    m_previousDevice = previousMouseRegistration();
    // Keep legacy button and wheel messages for SDL, and take motion from raw
    // input so it continues even when the hidden pointer is at the clip edge.
    const RAWINPUTDEVICE device {GenericDesktop, Mouse, 0, videoWindow};
    if (!RegisterRawInputDevices(&device, 1, sizeof(device))) {
        SDL_LogWarn(SDL_LOG_CATEGORY_INPUT, "Could not register embedded relative mouse: %lu", GetLastError());
        return false;
    }
    if (!confineCursor(bounds)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_INPUT, "Could not confine embedded relative mouse: %lu", GetLastError());
        RegisterRawInputDevices(&m_previousDevice, 1, sizeof(m_previousDevice));
        return false;
    }

    m_window = videoWindow;
    m_windowId = SDL_GetWindowID(sdl);
    SDL_ShowCursor(SDL_DISABLE);
    SetCursor(nullptr);
    return true;
}

void WinRelativeMouseCapture::stop()
{
    if (!active()) return;

    const HWND window = m_window;
    m_window = nullptr;
    m_lastAbsolutePosition.reset();
    RegisterRawInputDevices(&m_previousDevice, 1, sizeof(m_previousDevice));

    const HWND frame = GetAncestor(window, GA_ROOT);
    const bool foreground = frame && GetForegroundWindow() == frame;
    RECT current {};
    const bool ownsClip = GetClipCursor(&current) && EqualRect(&current, &m_appliedClip);
    // A prior clip can belong to another stream window. Release cursor
    // confinement here while leaving a newly focused window's clip intact.
    if ((foreground || ownsClip) && !ClipCursor(nullptr)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_INPUT, "Could not release embedded relative mouse confinement: %lu", GetLastError());
    }
    SDL_ShowCursor(SDL_ENABLE);
    if (foreground) {
        SetCursor(LoadCursor(nullptr, IDC_ARROW));
    }
}

bool WinRelativeMouseCapture::confineCursor(const RECT& bounds)
{
    if (!ClipCursor(&bounds)) return false;

    m_clipBounds = bounds;
    m_appliedClip = bounds;
    // Windows may adjust the rectangle before applying it.
    GetClipCursor(&m_appliedClip);
    return true;
}

void WinRelativeMouseCapture::refreshBounds()
{
    if (!active() || GetFocus() != m_window ||
        GetForegroundWindow() != GetAncestor(m_window, GA_ROOT)) {
        return;
    }

    const RECT bounds = clientBoundsOnScreen(m_window);
    if (!IsRectEmpty(&bounds) && !EqualRect(&bounds, &m_clipBounds)) {
        confineCursor(bounds);
    }
}

void WinRelativeMouseCapture::readMotion(HRAWINPUT input)
{
    if (!active() || GetFocus() != m_window ||
        GetForegroundWindow() != GetAncestor(m_window, GA_ROOT)) {
        return;
    }

    RAWINPUT report {};
    UINT size = sizeof(report);
    if (GetRawInputData(input, RID_INPUT, &report, &size, sizeof(RAWINPUTHEADER)) == static_cast<UINT>(-1) ||
        report.header.dwType != RIM_TYPEMOUSE) {
        return;
    }
    const RAWMOUSE& mouse = report.data.mouse;
    // Windows tags mouse messages promoted from touch or pen with this signature.
    if ((mouse.ulExtraInformation & 0xffffff00u) == 0xff515700u) return;

    LONG dx = mouse.lLastX;
    LONG dy = mouse.lLastY;
    if (mouse.usFlags & MOUSE_MOVE_ABSOLUTE) {
        const bool virtualDesktop = (mouse.usFlags & MOUSE_VIRTUAL_DESKTOP) != 0;
        const POINT position {
            MulDiv(dx, GetSystemMetrics(virtualDesktop ? SM_CXVIRTUALSCREEN : SM_CXSCREEN), 65535),
            MulDiv(dy, GetSystemMetrics(virtualDesktop ? SM_CYVIRTUALSCREEN : SM_CYSCREEN), 65535)
        };
        if (m_absoluteDevice != report.header.hDevice || !m_lastAbsolutePosition) {
            m_absoluteDevice = report.header.hDevice;
            m_lastAbsolutePosition = position;
            return;
        }
        dx = position.x - m_lastAbsolutePosition->x;
        dy = position.y - m_lastAbsolutePosition->y;
        m_lastAbsolutePosition = position;
    }
    if (dx == 0 && dy == 0) return;

    SDL_Event event {};
    event.type = SDL_MOUSEMOTION;
    event.motion.windowID = m_windowId;
    event.motion.which = DeviceId;
    event.motion.x = (m_clipBounds.right - m_clipBounds.left) / 2;
    event.motion.y = (m_clipBounds.bottom - m_clipBounds.top) / 2;
    event.motion.xrel = dx;
    event.motion.yrel = dy;
    SDL_PushEvent(&event);
}
