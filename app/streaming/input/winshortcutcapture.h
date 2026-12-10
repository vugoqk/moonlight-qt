#pragma once

#include <qt_windows.h>
#include <array>

class WinShortcutCapture
{
public:
    explicit WinShortcutCapture(HWND window) : m_window(window) {}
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
    HHOOK m_hook = nullptr;
    std::array<Key, 5> m_keys {{{VK_LWIN}, {VK_RWIN}, {VK_TAB}, {VK_ESCAPE}, {VK_SNAPSHOT}}};
};
