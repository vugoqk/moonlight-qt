#pragma once

#include <QAbstractNativeEventFilter>
#include <QObject>
#include <QPointer>
#include <QQuickItem>
#include <QString>
#include <QWindow>

#ifdef Q_OS_WIN32
#include <qt_windows.h>
#endif

class WindowsWindowChrome : public QObject, public QAbstractNativeEventFilter
{
    Q_OBJECT
    Q_PROPERTY(QWindow* window READ window WRITE setWindow NOTIFY windowChanged)
    Q_PROPERTY(QQuickItem* titleBar READ titleBar WRITE setTitleBar NOTIFY titleBarChanged)
    Q_PROPERTY(QQuickItem* additionalDragArea READ additionalDragArea WRITE setAdditionalDragArea NOTIFY additionalDragAreaChanged)
    Q_PROPERTY(bool maximized READ isMaximized NOTIFY maximizedChanged)
    Q_PROPERTY(bool fullscreen READ isFullscreen NOTIFY fullscreenChanged)

public:
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    using NativeEventResult = qintptr;
#else
    using NativeEventResult = long;
#endif

    explicit WindowsWindowChrome(QObject* parent = nullptr);
    ~WindowsWindowChrome() override;

    QWindow* window() const;
    void setWindow(QWindow* window);

    QQuickItem* titleBar() const;
    void setTitleBar(QQuickItem* titleBar);

    QQuickItem* additionalDragArea() const { return m_AdditionalDragArea; }
    void setAdditionalDragArea(QQuickItem* area)
    {
        if (m_AdditionalDragArea == area) return;
        m_AdditionalDragArea = area;
        emit additionalDragAreaChanged();
    }

    bool isMaximized() const;
    bool isFullscreen() const { return m_Fullscreen; }
    bool setFullscreen(bool fullscreen, bool restoreMaximized = false);

    Q_INVOKABLE void activate();
    Q_INVOKABLE void minimize();
    Q_INVOKABLE void toggleMaximized();
    Q_INVOKABLE void close();

    bool nativeEventFilter(const QByteArray& eventType, void* message, NativeEventResult* result) override;

signals:
    void windowChanged();
    void titleBarChanged();
    void additionalDragAreaChanged();
    void maximizedChanged();
    void fullscreenChanged();

private:
    void postSystemCommand(unsigned int command, const QString& action);
    void logWindowState(const QString& action, const char* phase) const;
    void scheduleNativeStateUpdate();

    QPointer<QWindow> m_Window;
    QPointer<QQuickItem> m_TitleBar;
    QPointer<QQuickItem> m_AdditionalDragArea;
    WId m_WindowId = 0;
    bool m_Installed = false;
    bool m_Maximized = false;
    bool m_Fullscreen = false;
#ifdef Q_OS_WIN32
    WINDOWPLACEMENT m_WindowedPlacement { sizeof(WINDOWPLACEMENT) };
#endif
    bool m_StateUpdatePending = false;
};
