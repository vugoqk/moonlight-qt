#pragma once

#include <QtGlobal>
#include <QString>
#include <QPoint>
#include <SDL_keycode.h>
#include <functional>
#include <optional>

#include "settings/streamingpreferences.h"

struct SDL_Window;
struct DisplayTabSession;
class NvComputer;
class QRect;
class QSize;
class QWindow;

bool isDetachedStreamWindow();
quint32 streamWindowParentSession();
QString streamWindowDetachedTarget();
QSize streamWindowDetachedVideoSize();
std::optional<StreamingPreferences::MouseSelection> streamWindowInitialMouseSelection();
void reportStreamWindowMouseSelection(SDL_Window* window, StreamingPreferences::MouseSelection selection);
QString streamWindowHostUuid();
quint16 streamWindowHostHttpsPort();
void attachStreamWindowTabs(SDL_Window* window, NvComputer* computer, const QString& appName,
                            const DisplayTabSession& session, const QSize& streamSize,
                            bool windowed, bool maximized, bool minimized,
                            StreamingPreferences* preferences, std::function<void()> frameChanged,
                            std::function<void(int, int)> streamSizeChanged, std::function<void(QPoint)> openMenu,
                            std::function<bool(SDL_Keycode, bool)> shortcut,
                            StreamingPreferences::MouseSelection mouseSelection,
                            std::function<void(StreamingPreferences::MouseSelection)> mouseSelectionChanged);
void updateStreamWindowTabSession(SDL_Window* window, const DisplayTabSession& session, const QSize& streamSize);
void showStreamWindowFrame(SDL_Window* window);
void closeStreamWindowTransients(SDL_Window* window);
bool setStreamWindowFrameFullscreen(SDL_Window* window, bool fullscreen);
bool streamWindowFrameFullscreen(SDL_Window* window);
void applyStreamWindowPendingVideoFit(SDL_Window* window);
QWindow* streamWindowFrame(SDL_Window* window);
QRect streamWindowVideoRect(SDL_Window* window);
bool streamWindowHasFrame(SDL_Window* window);
bool streamWindowFrameHidden(SDL_Window* window);
bool minimizeStreamWindowFrame(SDL_Window* window);
// SDL window-event data1 marks focus notifications from the native video child.
constexpr Sint32 StreamWindowNativeKeyboardFocus = 1;
bool setStreamWindowKeyboardGrab(SDL_Window* window, bool grab);
bool streamWindowKeyboardGrabActive(SDL_Window* window);
void setStreamWindowRelativeMouseCapture(SDL_Window* window, bool active);
bool streamWindowRelativeMouseCaptureActive(SDL_Window* window);
