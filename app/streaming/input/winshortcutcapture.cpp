#include "winshortcutcapture.h"

#include <SDL_log.h>
#include <algorithm>
#include <cstdint>

thread_local WinShortcutCapture* WinShortcutCapture::s_active = nullptr;

WinShortcutCapture::~WinShortcutCapture()
{
    stop();
}

bool WinShortcutCapture::videoHasFocus() const
{
    return GetFocus() == m_window && GetForegroundWindow() == GetAncestor(m_window, GA_ROOT);
}

bool WinShortcutCapture::start()
{
    if (!videoHasFocus()) {
        stop();
        return false;
    }
    if (m_hook) {
        return true;
    }
    if (s_active) {
        return false;
    }

    for (auto& key : m_keys) {
        // Windows must see the release of any key it saw go down before the grab.
        key.alreadyDown = (GetAsyncKeyState(static_cast<int>(key.virtualKey)) & 0x8000) != 0;
    }
    m_hook = SetWindowsHookExW(WH_KEYBOARD_LL, keyboardHook, GetModuleHandleW(nullptr), 0);
    if (!m_hook) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "Could not capture Windows shortcuts: error %lu",
                    GetLastError());
        return false;
    }
    s_active = this;
    return true;
}

void WinShortcutCapture::stop()
{
    if (!m_hook) {
        return;
    }

    UnhookWindowsHookEx(m_hook);
    m_hook = nullptr;
    s_active = nullptr;
    for (auto& key : m_keys) {
        if (key.captured) {
            key.captured = false;
            sendToVideo(key.downEvent, false, true);
        }
    }
}

void WinShortcutCapture::sendToVideo(const KBDLLHOOKSTRUCT& event, bool pressed,
                                     bool wasPressed) const
{
    // Reuse SDL's WM_KEY* path, including its scancode mapping and modifier state.
    // This message only goes to our own video child. Windows never sees it as
    // physical input, so a forwarded Win key cannot trigger the client shell.
    std::uint32_t flags = 1u | ((event.scanCode & 0xFFu) << 16);
    if (event.flags & LLKHF_EXTENDED) {
        flags |= 1u << 24;
    }
    if (wasPressed) {
        flags |= 1u << 30;
    }
    if (!pressed) {
        flags |= 1u << 31;
    }
    SendMessageW(m_window, pressed ? WM_KEYDOWN : WM_KEYUP, event.vkCode, flags);
}

LRESULT CALLBACK WinShortcutCapture::keyboardHook(int code, WPARAM message, LPARAM event)
{
    auto* capture = s_active;
    if (code != HC_ACTION || !capture || !capture->videoHasFocus()) {
        return CallNextHookEx(nullptr, code, message, event);
    }

    const auto& keyEvent = *reinterpret_cast<const KBDLLHOOKSTRUCT*>(event);
    auto key = std::find_if(capture->m_keys.begin(), capture->m_keys.end(), [&](const Key& state) {
        return state.virtualKey == keyEvent.vkCode;
    });
    if (key == capture->m_keys.end()) {
        return CallNextHookEx(nullptr, code, message, event);
    }

    const bool pressed = !(keyEvent.flags & LLKHF_UP);
    if (key->alreadyDown) {
        key->alreadyDown = pressed;
        return CallNextHookEx(nullptr, code, message, event);
    }
    // Some keyboards send Print Screen only on release. SDL handles that pair.
    if (!pressed && !key->captured && keyEvent.vkCode != VK_SNAPSHOT) {
        return CallNextHookEx(nullptr, code, message, event);
    }

    const bool wasPressed = key->captured;
    key->captured = pressed;
    if (pressed) {
        key->downEvent = keyEvent;
    }
    capture->sendToVideo(keyEvent, pressed, wasPressed);
    return 1;
}
