#include "winshortcutcapture.h"

#include <SDL_events.h>
#include <SDL_log.h>
#include <algorithm>
#include <cstdint>

namespace {
constexpr std::array<SDL_Scancode, 4> arrowScancodes {
    SDL_SCANCODE_LEFT, SDL_SCANCODE_UP, SDL_SCANCODE_RIGHT, SDL_SCANCODE_DOWN
};

bool isArrowKey(DWORD key)
{
    return key >= VK_LEFT && key <= VK_DOWN;
}
}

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
    const bool winKey = event.vkCode == VK_LWIN || event.vkCode == VK_RWIN;
    if (winKey || isArrowKey(event.vkCode)) {
        if (pressed && wasPressed) {
            return;
        }

        SDL_Keymod modifiers = SDL_GetModState();
        SDL_Scancode scancode;
        if (winKey) {
            // A grabbed Win key stays up in Windows' key state. SDL checks
            // that state each pump for the Qt-framed video and would release
            // a WM_KEYDOWN immediately. Carry the modifier separately.
            const bool left = event.vkCode == VK_LWIN;
            const SDL_Keymod mask = left ? KMOD_LGUI : KMOD_RGUI;
            modifiers = static_cast<SDL_Keymod>(pressed ? modifiers | mask : modifiers & ~mask);
            SDL_SetModState(modifiers);
            scancode = left ? SDL_SCANCODE_LGUI : SDL_SCANCODE_RGUI;
        }
        else {
            // A mapped navigation VK can arrive without an extended scan
            // code. SDL can otherwise interpret it as a numeric keypad key.
            scancode = arrowScancodes[event.vkCode - VK_LEFT];
        }

        SDL_Event key {};
        key.type = pressed ? SDL_KEYDOWN : SDL_KEYUP;
        key.key.windowID = m_sdlWindowId;
        key.key.state = pressed ? SDL_PRESSED : SDL_RELEASED;
        key.key.keysym = {scancode, SDL_GetKeyFromScancode(scancode),
                          static_cast<Uint16>(modifiers), 0};
        if (SDL_PushEvent(&key) < 0) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "Could not queue captured key transition: %s", SDL_GetError());
        }
        return;
    }

    // Reuse SDL's WM_KEY* path, including its scancode mapping and modifier state.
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

    if (isArrowKey(keyEvent.vkCode) && !key->captured && keyEvent.scanCode != 0 &&
        ((keyEvent.flags & LLKHF_EXTENDED) || !(keyEvent.flags & LLKHF_INJECTED))) {
        // Leave physical arrow and numeric keypad events on the native path.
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
