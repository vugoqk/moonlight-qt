#pragma once

#include <qt_windows.h>
#include <SDL_stdinc.h>
#include <array>

class WinShortcutCapture
{
public:
    WinShortcutCapture(HWND window, Uint32 sdlWindowId)
        : m_window(window), m_sdlWindowId(sdlWindowId) {}
    ~WinShortcutCapture();
    WinShortcutCapture(const WinShortcutCapture&) = delete;
    WinShortcutCapture& operator=(const WinShortcutCapture&) = delete;

    bool start();
    void stop();
    bool active() const { return m_hook != nullptr; }

private:
    struct Key {
        DWORD virtualKey;
        KBDLLHOOKSTRUCT downEvent {};
        bool captured = false;
        bool alreadyDown = false;
    };

    bool videoHasFocus() const;
    void sendToVideo(const KBDLLHOOKSTRUCT& event, bool pressed, bool wasPressed) const;
    static LRESULT CALLBACK keyboardHook(int code, WPARAM message, LPARAM event);
    static thread_local WinShortcutCapture* s_active;

    HWND m_window;
    Uint32 m_sdlWindowId;
    HHOOK m_hook = nullptr;
    std::array<Key, 9> m_keys {{{VK_LWIN}, {VK_RWIN}, {VK_TAB}, {VK_ESCAPE}, {VK_SNAPSHOT},
                                {VK_LEFT}, {VK_UP}, {VK_RIGHT}, {VK_DOWN}}};
};
