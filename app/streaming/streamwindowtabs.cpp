#include "streamwindowtabs.h"

#include "backend/nvcomputer.h"
#include "backend/nvhttp.h"
#include "gui/windowswindowchrome.h"
#include "settings/streamingpreferences.h"
#include "video/overlaymenubutton.h"
#include "input/winrelativemouse.h"
#include "input/winshortcutcapture.h"

#include <QCoreApplication>
#include <QCursor>
#include <QEvent>
#include <QKeyEvent>
#include <QQmlContext>
#include <QQmlError>
#include <QQuickView>
#include <QIcon>
#include <QJsonArray>
#include <QJsonDocument>
#include <QPainter>
#include <QProcess>
#include <QQmlEngine>
#include <QQuickImageProvider>
#include <QRunnable>
#include <QThread>
#include <QThreadPool>
#include <QUuid>

#include <SDL.h>
#include <SDL_syswm.h>
#include <commctrl.h>

#include <algorithm>
#include <chrono>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>

namespace {
constexpr char RootEnvironment[] = "MOONLIGHT_VIDEO_TAB_ROOT";
constexpr char SecretEnvironment[] = "MOONLIGHT_VIDEO_TAB_GROUP";
constexpr char ParentEnvironment[] = "MOONLIGHT_VIDEO_TAB_PARENT_SESSION";
constexpr char TargetEnvironment[] = "MOONLIGHT_VIDEO_TAB_TARGET";
constexpr char VideoWidthEnvironment[] = "MOONLIGHT_VIDEO_TAB_VIDEO_WIDTH";
constexpr char VideoHeightEnvironment[] = "MOONLIGHT_VIDEO_TAB_VIDEO_HEIGHT";
constexpr char TicketEnvironment[] = "MOONLIGHT_VIDEO_TAB_TICKET";
constexpr char MouseModeEnvironment[] = "MOONLIGHT_VIDEO_TAB_MOUSE_MODE";
constexpr char LastAbsoluteModeEnvironment[] = "MOONLIGHT_VIDEO_TAB_LAST_ABSOLUTE_MOUSE_MODE";
constexpr char HostUuidEnvironment[] = "MOONLIGHT_VIDEO_TAB_HOST_UUID";
constexpr char HostHttpsPortEnvironment[] = "MOONLIGHT_VIDEO_TAB_HOST_HTTPS_PORT";
constexpr wchar_t GroupProperty[] = L"Moonlight.VideoTabs.Root";
constexpr wchar_t SessionProperty[] = L"Moonlight.VideoTabs.Session";
constexpr wchar_t ControllerProperty[] = L"Moonlight.VideoTabs.Controller";
constexpr wchar_t FrameProperty[] = L"Moonlight.VideoTabs.Frame";
constexpr wchar_t VideoProperty[] = L"Moonlight.VideoTabs.Video";
constexpr wchar_t FullscreenProperty[] = L"Moonlight.VideoTabs.Fullscreen";
constexpr wchar_t PendingProperty[] = L"Moonlight.VideoTabs.Pending";
constexpr ULONG_PTR CopyDataType = 0x4d4c5453;
constexpr UINT_PTR UpdateTimer = 0x4d4c;
constexpr UINT TabDragHover = WM_APP + 0x4d;
constexpr UINT TabNetworkDone = WM_APP + 0x4e;
constexpr int TitleHeight = 56;
constexpr int AutoWindowInset = 16;
constexpr double AutoWindowScale = 0.8;

using MouseSelection = StreamingPreferences::MouseSelection;

std::optional<MouseSelection> decodeMouseSelection(int mode, int lastAbsolute)
{
    using Prefs = StreamingPreferences;
    if (mode < Prefs::MM_RELATIVE || mode > Prefs::MM_ABSOLUTE_LOCAL ||
        (lastAbsolute != Prefs::MM_ABSOLUTE_VIDEO && lastAbsolute != Prefs::MM_ABSOLUTE_LOCAL)) {
        return {};
    }
    return MouseSelection {static_cast<Prefs::MouseMode>(mode),
                           static_cast<Prefs::MouseMode>(mode == Prefs::MM_RELATIVE ? lastAbsolute : mode)};
}

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

QString translated(const char* text)
{
    return QCoreApplication::translate("StreamWindowTabs", text);
}

QString windowId(HWND window)
{
    return QString::number(reinterpret_cast<quintptr>(window), 16);
}

HWND asWindow(const QString& id)
{
    return reinterpret_cast<HWND>(quintptr(id.toULongLong(nullptr, 16)));
}

bool send(HWND destination, HWND sender, const QJsonObject& message)
{
    const auto data = QJsonDocument(message).toJson(QJsonDocument::Compact);
    COPYDATASTRUCT wire { CopyDataType, DWORD(data.size()), const_cast<char*>(data.constData()) };
    DWORD_PTR result = 0;
    return SendMessageTimeoutW(destination, WM_COPYDATA, reinterpret_cast<WPARAM>(sender),
                               reinterpret_cast<LPARAM>(&wire), SMTO_ABORTIFHUNG | SMTO_BLOCK,
                               180, &result) && result == TRUE;
}

void sendLater(HWND destination, HWND sender, QJsonObject message)
{
    QThreadPool::globalInstance()->start(QRunnable::create([destination, sender, message = std::move(message)] {
        send(destination, sender, message);
    }));
}

QJsonObject receive(LPARAM parameter)
{
    const auto* wire = reinterpret_cast<const COPYDATASTRUCT*>(parameter);
    if (!wire || wire->dwData != CopyDataType || !wire->lpData || wire->cbData > 65536) {
        return {};
    }
    return QJsonDocument::fromJson(QByteArray(static_cast<const char*>(wire->lpData), int(wire->cbData))).object();
}

QRect windowRect(HWND window)
{
    RECT bounds {};
    GetWindowRect(window, &bounds);
    return { bounds.left, bounds.top, bounds.right - bounds.left, bounds.bottom - bounds.top };
}

QSize windowClientSize(HWND window)
{
    RECT bounds {};
    return GetClientRect(window, &bounds) ? QSize(bounds.right, bounds.bottom) : QSize();
}

int scaleForWindow(HWND window, int logical)
{
    return MulDiv(logical, GetDpiForWindow(window), 96);
}

struct WindowedArea
{
    QRect bounds;
    QSize maxSize;

    QRect constrain(QRect placement) const
    {
        placement.setSize(placement.size().boundedTo(maxSize));
        placement.moveTopLeft({qBound(bounds.x(), placement.x(), bounds.x() + bounds.width() - placement.width()),
                               qBound(bounds.y(), placement.y(), bounds.y() + bounds.height() - placement.height())});
        return placement;
    }
};

std::optional<WindowedArea> automaticWindowArea(HMONITOR monitor, int inset)
{
    MONITORINFO info {sizeof(info)};
    if (!monitor || !GetMonitorInfoW(monitor, &info)) return std::nullopt;

    const auto& work = info.rcWork;
    const QRect area(work.left, work.top, work.right - work.left, work.bottom - work.top);
    if (area.isEmpty()) return std::nullopt;

    inset = qMin(inset, qMin(area.width(), area.height()) / 10);
    const auto insetArea = area.adjusted(inset, inset, -inset, -inset);
    return WindowedArea {insetArea, (area.size() * AutoWindowScale).boundedTo(insetArea.size())};
}

bool validVideoSize(const QSize& size)
{
    return !size.isEmpty() && size.width() <= 16384 && size.height() <= 16384;
}

QSize fitVideoSize(const QSize& video, const QSize& available)
{
    const double scale = std::min(double(available.width()) / video.width(),
                                  double(available.height()) / video.height());
    return {qBound(1, qRound(video.width() * scale), available.width()),
            qBound(1, qRound(video.height() * scale), available.height())};
}

QSize detachedVideoSize(const QSize& destination, const QSize& originDisplay, const QSize& originVideo)
{
    if (!validVideoSize(destination)) return {};
    // Follow the target aspect while preserving any sampling reduction on the original stream.
    const double scale = validVideoSize(originDisplay) && validVideoSize(originVideo) ?
        std::min({1.0, double(originVideo.width()) / originDisplay.width(),
                       double(originVideo.height()) / originDisplay.height()}) : 1.0;
    return {qMax(2, qRound(destination.width() * scale) & ~1),
            qMax(2, qRound(destination.height() * scale) & ~1)};
}

HWND frameWindow(HWND video)
{
    const auto frame = reinterpret_cast<HWND>(GetPropW(video, FrameProperty));
    return frame ? frame : video;
}

void closeVideoWindow(HWND video)
{
    // The frame can disappear while the SDL window shuts down the stream.
    ShowWindowAsync(frameWindow(video), SW_HIDE);
    PostMessageW(video, WM_CLOSE, 0, 0);
}

bool inTitleBar(HWND window, const QPoint& screenPoint)
{
    POINT origin {};
    return !GetPropW(window, FullscreenProperty) && !IsIconic(window) &&
           ClientToScreen(window, &origin) && windowRect(window).contains(screenPoint) &&
           screenPoint.y() >= origin.y && screenPoint.y() < origin.y + scaleForWindow(window, TitleHeight);
}

struct Host
{
    NvAddress address;
    quint16 port = 0;
    QSslCertificate certificate;
    QString uuid;
    QString appName;
};

struct Display
{
    QString id;
    QString label;
    QString removeToken;
    bool primary = false;
    QSize desktopSize;
};

struct StreamTitle
{
    QString host;
    QString app;

    QString text() const { return host + QStringLiteral(" · ") + app; }
};

struct View
{
    quint32 session = 0;
    QString active;
    QStringList tabs;
    QSize streamSize;
    QRect initialBounds;
    bool initialMaximized = false;
    QString requested;
    bool streamSizeFollowsDisplay = false;
    quint64 sessionRevision = 0;
};

struct DisplaySwitch
{
    quint32 session;
    QString device;
    QSize streamSize;
};

struct Reply
{
    bool success = false;
    bool canCreate = false;
    QVariantList displays;
    QString device;
    QString error;
    QSize streamSize;
    std::vector<DisplaySwitch> switched;
};

using Work = std::function<Reply(NvHTTP&)>;
using Completion = std::function<void(const Reply&)>;

struct Background
{
    std::mutex mutex;
    std::optional<Reply> reply;
};

std::optional<Reply> takeReply(std::shared_ptr<Background>& task)
{
    if (!task) return std::nullopt;
    std::optional<Reply> result;
    {
        std::lock_guard lock(task->mutex);
        result = std::move(task->reply);
    }
    if (result) task.reset();
    return result;
}

bool ok(const QJsonObject& result)
{
    return result.value("status_code").toInt() == 200;
}

std::optional<QSize> switchDisplay(NvHTTP& http, quint32 session, const QString& device)
{
    const QJsonObject view {{ "action", "view" }, { "session_id", double(session) }};
    auto result = http.videoDisplayCommand({{ "action", "switch" }, { "session_id", double(session) },
                                            { "device_id", device }, { "follow_display_size", true }});
    const auto started = Clock::now();
    const auto deadline = started + 5500ms;
    while (ok(result) && Clock::now() < deadline) {
        if (result.value("device_id").toString() == device) {
            return QSize(result.value("video_width").toInt(), result.value("video_height").toInt());
        }
        if (result.value("requested_device_id").toString() != device) {
            return std::nullopt;
        }
        QThread::msleep(Clock::now() - started < 1s ? 40 : 80);
        result = http.videoDisplayCommand(view);
    }
    return std::nullopt;
}

std::unique_ptr<QQuickView> openPendingFrame(const StreamTitle& title, const Display& row, const QRect& bounds);

class TabGroup
{
public:
    TabGroup(HWND window, Host connection, const DisplayTabSession& session, QSize streamSize, QString secret,
             StreamTitle title, MouseSelection mouseSelection)
        : m_root(window), m_host(std::move(connection)), m_secret(std::move(secret)), m_title(std::move(title)),
          m_mouseSelection(mouseSelection)
    {
        m_views.emplace(window, View { session.id, session.device, {session.device}, streamSize });
        SetPropW(m_root, SessionProperty, reinterpret_cast<HANDLE>(quintptr(session.id)));
    }

    ~TabGroup()
    {
        RemovePropW(m_root, SessionProperty);
        for (const auto& [window, view] : m_views) {
            if (window != m_root) {
                closeVideoWindow(window);
            }
        }
    }

    void updateSession(HWND window, quint32 session, const QString& device, const QSize& size, quint64 revision)
    {
        const auto member = m_views.find(window);
        if (member == m_views.end() || revision <= member->second.sessionRevision) return;

        auto& view = member->second;
        view.session = session;
        view.sessionRevision = revision;
        view.requested.clear();
        if (session) {
            view.active = device;
            if (validVideoSize(size)) view.streamSize = size;
            view.streamSizeFollowsDisplay = false;
            m_refreshTask.reset();
            m_refresh = Clock::now();
        }
        if (window == m_root) {
            if (session) SetPropW(m_root, SessionProperty, reinterpret_cast<HANDLE>(quintptr(session)));
            else RemovePropW(m_root, SessionProperty);
        }

        // A pending switch belongs to the old connection, even if the host reuses its ID.
        if (m_switchWindow == window) {
            m_task.reset();
            m_completion = {};
            m_switchWindow = nullptr;
        }
        m_commands.erase(std::remove_if(m_commands.begin(), m_commands.end(), [&](const auto& entry) {
            return entry.first == window && entry.second.value("action").toString() == "select";
        }), m_commands.end());
        if (m_error == translated("Could not switch to the selected display.")) m_error.clear();
        m_dirty = true;
    }

    void queue(HWND sender, QJsonObject command)
    {
        const auto action = command.value("action").toString();
        if (action == "bind_session") {
            updateSession(sender, quint32(command.value("session").toInteger()), command.value("id").toString(),
                          QSize(command.value("video_width").toInt(), command.value("video_height").toInt()),
                          quint64(command.value("session_revision").toInteger()));
            return;
        }
        if (action == "mouse_selection") {
            const auto selection = decodeMouseSelection(command.value("mouse_mode").toInt(-1),
                                                        command.value("last_absolute_mode").toInt(-1));
            if (selection && (selection->mode != m_mouseSelection.mode ||
                              selection->lastAbsoluteMode != m_mouseSelection.lastAbsoluteMode)) {
                m_mouseSelection = *selection;
                ++m_mouseRevision;
                m_dirty = true;
            }
            return;
        }
        if (action == "select") {
            const auto member = m_views.find(sender);
            const auto id = command.value("id").toString();
            if (member == m_views.end() || !member->second.session || isPendingTab(sender, id) || !display(id)) return;
            auto& view = member->second;
            if (view.requested == id || (view.requested.isEmpty() && view.active == id)) return;

            // Retain the last queued choice while an earlier switch completes.
            m_commands.erase(std::remove_if(m_commands.begin(), m_commands.end(), [&](const auto& entry) {
                return entry.first == sender && entry.second.value("action").toString() == "select";
            }), m_commands.end());
            view.requested = id;
            m_dirty = true;
        }
        auto& queue = action == "drop" || action == "register" || action == "gone" ? m_windowCommands : m_commands;
        queue.emplace_back(sender, std::move(command));
    }

    bool accepts(HWND sender, const QJsonObject& command) const
    {
        if (command.value("group").toString() != m_secret) {
            return false;
        }
        if (command.value("action").toString() == "register") {
            DWORD pid = 0;
            GetWindowThreadProcessId(sender, &pid);
            return m_tearOut && !m_tearOut->video && m_tearOut->pid == pid &&
                   m_tearOut->ticket == command.value("ticket").toString();
        }
        return m_views.count(sender) != 0;
    }

    void tick()
    {
        checkPendingWindow();
        while (!m_windowCommands.empty()) {
            auto [window, command] = std::move(m_windowCommands.front());
            m_windowCommands.pop_front();
            dispatch(window, command);
        }
        if (auto result = takeReply(m_task)) {
            m_switchWindow = nullptr;
            if (!result->error.isEmpty()) {
                m_error = result->error;
            }
            auto completion = std::exchange(m_completion, {});
            completion(*result);
            m_dirty = true;
        }

        if (!m_task) {
            while (!m_commands.empty() && !m_task) {
                auto [window, command] = std::move(m_commands.front());
                m_commands.pop_front();
                dispatch(window, command);
            }
            if (!m_task) {
                if (auto result = takeReply(m_refreshTask)) {
                    applyDisplayList(*result);
                }
                if (!m_refreshTask && Clock::now() >= m_refresh) {
                    refresh();
                }
            }
        }
        if (m_dirty) {
            m_dirty = false;
            ensureMainViewHasTab();
            closeEmptyViews();
            ++m_revision;
            for (const auto& [window, view] : m_views) {
                if (window != m_root) {
                    sendLater(window, m_root, snapshot(window));
                }
            }
        }
    }

    QJsonObject snapshot(HWND window) const
    {
        QJsonArray rows;
        const auto& view = m_views.at(window);
        for (const auto& id : view.tabs) {
            // Keep ownership with the source until the new video window is ready.
            if (isPendingTab(window, id)) {
                continue;
            }
            if (const auto* row = display(id)) {
                rows.append(QJsonObject {{ "id", id }, { "label", row->label }, { "remove", !row->removeToken.isEmpty() }});
            }
        }
        return {{"group", m_secret}, {"action", "snapshot"}, {"revision", double(m_revision)},
                {"session_revision", double(view.sessionRevision)}, {"rows", rows}, {"active", view.active}, {"requested", view.requested},
                {"mouse_revision", double(m_mouseRevision)}, {"mouse_mode", int(m_mouseSelection.mode)},
                {"last_absolute_mode", int(m_mouseSelection.lastAbsoluteMode)},
                {"canCreate", m_canCreate}, {"error", m_error},
                {"video_width", view.streamSize.width()}, {"video_height", view.streamSize.height()},
                {"x", view.initialBounds.x()}, {"y", view.initialBounds.y()},
                {"width", view.initialBounds.width()}, {"height", view.initialBounds.height()},
                {"maximized", view.initialMaximized}};
    }

private:
    struct TearOut
    {
        HWND origin;
        QString tab;
        QString ticket;
        QRect bounds;
        QSize videoSize;
        Clock::time_point deadline;
        qint64 pid = 0;
        std::unique_ptr<QQuickView> preview;
        HWND video = nullptr;
        std::unique_ptr<void, decltype(&CloseHandle)> process {nullptr, &CloseHandle};
        QString fallback;
    };

    bool isPendingTab(HWND window, const QString& id) const
    {
        return m_tearOut && m_tearOut->origin == window && m_tearOut->tab == id;
    }

    void cancelPendingWindow(bool reportError)
    {
        auto pending = std::move(*m_tearOut);
        m_tearOut.reset();
        if (pending.process) {
            m_closingDetachedProcess = std::move(pending.process);
        }
        if (pending.video) {
            m_views.erase(pending.video);
            closeVideoWindow(pending.video);
        }
        const auto origin = m_views.find(pending.origin);
        if (!pending.fallback.isEmpty() && origin != m_views.end() && IsWindow(pending.origin)) {
            const auto& view = origin->second;
            if (view.tabs.contains(pending.tab) && (view.requested == pending.fallback ||
                (view.requested.isEmpty() && view.active == pending.fallback))) {
                queue(pending.origin, {{"action", "select"}, {"id", pending.tab},
                                       {"preserve_error", reportError}});
            }
        }
        if (reportError) {
            m_error = translated("Could not open the display in a new window.");
        }
        m_dirty = true;
    }

    void checkPendingWindow()
    {
        if (!m_tearOut) return;

        const auto& pending = *m_tearOut;
        const auto origin = m_views.find(pending.origin);
        if (origin == m_views.end() || !IsWindow(pending.origin) ||
            origin->second.tabs.size() < 2 || !origin->second.tabs.contains(pending.tab)) {
            cancelPendingWindow(false);
            return;
        }

        const bool canceled = pending.preview && !pending.preview->isVisible();
        if (!canceled && pending.video) {
            const auto frame = frameWindow(pending.video);
            if (frame != pending.video && IsWindowVisible(frame)) {
                auto& view = origin->second;
                const auto index = view.tabs.indexOf(pending.tab);
                view.tabs.removeAt(index);
                if (view.active == pending.tab && view.requested.isEmpty()) {
                    const auto& neighbor = view.tabs.at(qMin(index, view.tabs.size() - 1));
                    queue(pending.origin, {{"action", "select"}, {"id", neighbor}});
                }
                m_tearOut.reset();
                m_dirty = true;
                return;
            }
        }
        const bool exited = pending.process && WaitForSingleObject(pending.process.get(), 0) == WAIT_OBJECT_0;
        if (canceled || exited || Clock::now() >= pending.deadline) {
            cancelPendingWindow(!canceled);
        }
        else if (pending.pid == 0) {
            startPendingWindow();
        }
    }

    const Display* display(const QString& id) const
    {
        const auto found = std::find_if(m_displays.begin(), m_displays.end(), [&](const Display& row) {
            return row.id == id;
        });
        return found == m_displays.end() ? nullptr : &*found;
    }

    std::shared_ptr<Background> startRequest(Work work)
    {
        auto task = std::make_shared<Background>();
        QThreadPool::globalInstance()->start(QRunnable::create([task, host = m_host, root = m_root, work = std::move(work)] {
            NvHTTP http(host.address, host.port, host.certificate, true, nullptr, host.uuid);
            auto result = work(http);
            {
                std::lock_guard lock(task->mutex);
                task->reply = std::move(result);
            }
            if (GetPropW(root, GroupProperty) == root) {
                PostMessageW(root, TabNetworkDone, 0, 0);
            }
        }));
        return task;
    }

    void run(Work work, Completion completion, HWND switchWindow = nullptr)
    {
        m_switchWindow = switchWindow;
        m_completion = std::move(completion);
        m_task = startRequest(std::move(work));
    }

    void refresh()
    {
        m_refresh = Clock::now() + 1200ms;
        m_refreshTask = startRequest([](NvHTTP& http) {
            Reply result;
            result.displays = http.getDisplays(&result.canCreate, true);
            result.success = !result.displays.isEmpty();
            return result;
        });
    }

    void applyDisplayList(const Reply& result)
    {
        if (!result.success) return;
        m_canCreate = result.canCreate;
        std::vector<Display> displays;
        QStringList present;
        for (const auto& item : result.displays) {
            const auto row = item.toMap();
            const auto id = row.value("target").toString();
            if (id.isEmpty() || present.contains(id)) {
                continue;
            }
            present.append(id);
            const QSize desktopSize(row.value("displayWidth").toInt(), row.value("displayHeight").toInt());
            displays.push_back({ id, row.value("name").toString(), row.value("tabRemoveToken").toString(),
                                 row.value("primary").toBool(), desktopSize });
        }
        m_displays = std::move(displays);
        for (auto it = m_views.begin(); it != m_views.end();) {
            if (it->first != m_root && !IsWindow(it->first)) {
                if (!m_tearOut || it->first != m_tearOut->video) {
                    m_views.at(m_root).tabs.append(it->second.tabs);
                }
                it = m_views.erase(it);
                continue;
            }
            auto& tabs = it->second.tabs;
            tabs.erase(std::remove_if(tabs.begin(), tabs.end(), [&](const QString& id) {
                return !present.contains(id);
            }), tabs.end());
            ++it;
        }
        for (const auto& id : present) {
            if (std::none_of(m_views.begin(), m_views.end(), [&](const auto& item) { return item.second.tabs.contains(id); })) {
                m_views.at(m_root).tabs.append(id);
            }
        }
        for (const auto& [window, view] : m_views) {
            if (!view.tabs.contains(view.active) && !view.tabs.contains(view.requested)) {
                const auto fallback = view.tabs.isEmpty() ? present.value(0) : view.tabs.first();
                if (!fallback.isEmpty()) {
                    queue(window, {{"action", "select"}, {"id", fallback}});
                }
            }
        }
        m_dirty = true;
    }

    void select(HWND window, const QString& id, bool preserveError)
    {
        const auto member = m_views.find(window);
        if (member == m_views.end()) return;
        auto& view = member->second;
        if (!view.session || id == view.active || isPendingTab(window, id) || !display(id)) {
            if (view.requested == id) view.requested.clear();
            return;
        }
        if (!preserveError) m_error.clear();
        const auto session = view.session;
        run([session, id](NvHTTP& http) {
            Reply result;
            const auto size = switchDisplay(http, session, id);
            result.success = size.has_value();
            result.streamSize = size.value_or(QSize());
            if (!result.success) {
                result.error = translated("Could not switch to the selected display.");
            }
            return result;
        }, [this, window, session, id](const Reply& result) {
            const auto member = m_views.find(window);
            if (member == m_views.end() || member->second.session != session) return;
            auto& view = member->second;
            if (view.requested == id) view.requested.clear();
            if (result.success) {
                view.active = id;
                view.streamSizeFollowsDisplay = validVideoSize(result.streamSize);
                if (view.streamSizeFollowsDisplay) view.streamSize = result.streamSize;
                if (!view.tabs.contains(id) && view.requested.isEmpty() && !view.tabs.isEmpty()) {
                    queue(window, {{"action", "select"}, {"id", view.tabs.first()}});
                }
            }
        }, window);
    }

    void remove(const QString& id)
    {
        const auto* row = display(id);
        if (!row || row->removeToken.isEmpty()) {
            return;
        }
        m_refreshTask.reset();
        std::vector<std::pair<quint32, QString>> current;
        for (const auto& [owner, view] : m_views) {
            if (view.session && view.active == id) {
                auto next = view.tabs;
                next.removeAll(id);
                current.emplace_back(view.session, next.value(0));
            }
        }
        m_error.clear();
        run([token = row->removeToken, current](NvHTTP& http) {
            Reply result;
            const auto plan = http.videoDisplayCommand({{"action", "prepare_destroy"}, {"token", token}});
            if (!ok(plan)) {
                result.error = translated("Another active display is required before this virtual display can be removed.");
                return result;
            }
            result.device = plan.value("fallback_device_id").toString();
            for (const auto& [session, neighbor] : current) {
                const auto fallback = neighbor.isEmpty() ? result.device : neighbor;
                const auto size = switchDisplay(http, session, fallback);
                if (!size) {
                    result.error = translated("The backup display could not be opened. The virtual display was kept.");
                    return result;
                }
                result.switched.push_back({session, fallback, *size});
            }
            const auto response = http.videoDisplayCommand({{"action", "destroy"}, {"token", token}});
            result.success = ok(response);
            if (!result.success) {
                result.error = translated("The display is still being used by another stream.");
            }
            return result;
        }, [this, id](const Reply& result) {
            for (const auto& [session, fallback, size] : result.switched) {
                for (auto& [owner, view] : m_views) {
                    if (view.session == session && view.active == id) {
                        view.active = fallback;
                        view.streamSizeFollowsDisplay = validVideoSize(size);
                        if (view.streamSizeFollowsDisplay) view.streamSize = size;
                    }
                }
            }
            if (result.success) {
                m_displays.erase(std::remove_if(m_displays.begin(), m_displays.end(),
                    [&](const Display& row) { return row.id == id; }), m_displays.end());
                for (auto& [owner, view] : m_views) {
                    view.tabs.removeAll(id);
                }
                ensureMainViewHasTab();
                closeEmptyViews();
            }
            m_refresh = Clock::now();
        });
    }

    void ensureMainViewHasTab()
    {
        auto& main = m_views.at(m_root);
        if (!main.tabs.isEmpty() || m_displays.empty()) {
            return;
        }
        QString id = main.active;
        if (!display(id)) {
            const auto primary = std::find_if(m_displays.begin(), m_displays.end(), [](const Display& item) { return item.primary; });
            id = primary == m_displays.end() ? m_displays.front().id : primary->id;
        }
        for (auto& [window, view] : m_views) {
            if (window != m_root) {
                view.tabs.removeAll(id);
            }
        }
        main.tabs.append(id);
    }

    void closeEmptyViews()
    {
        for (auto it = m_views.begin(); it != m_views.end();) {
            if (it->first != m_root && it->second.tabs.isEmpty()) {
                closeVideoWindow(it->first);
                it = m_views.erase(it);
            }
            else {
                ++it;
            }
        }
    }

    void moveTab(HWND origin, HWND destination, const QString& id, int index)
    {
        if (!m_views.count(origin) || !m_views.count(destination) ||
            isPendingTab(origin, id) || !m_views.at(origin).tabs.contains(id)) {
            return;
        }
        if (m_tearOut && (origin == m_tearOut->video || destination == m_tearOut->video)) {
            return;
        }
        if (origin != destination && m_tearOut &&
            m_tearOut->origin == origin && m_views.at(origin).tabs.size() == 2) {
            cancelPendingWindow(false);
        }
        if (origin != destination && origin == m_root && m_views.at(origin).tabs.size() == 1) {
            // Move the main video window to the destination and let it own the merged group.
            const auto target = windowRect(frameWindow(destination));
            m_views.at(origin).tabs.append(m_views.at(destination).tabs);
            m_views.at(destination).tabs.clear();
            SetWindowPos(frameWindow(origin), HWND_TOP, target.x(), target.y(), target.width(), target.height(), SWP_NOACTIVATE);
            closeEmptyViews();
            m_dirty = true;
            return;
        }
        auto& source = m_views.at(origin);
        auto& target = m_views.at(destination);
        source.tabs.removeAll(id);
        if (m_tearOut && m_tearOut->origin == destination) {
            const auto pendingIndex = target.tabs.indexOf(m_tearOut->tab);
            if (pendingIndex >= 0 && pendingIndex <= index) {
                ++index;
            }
        }
        target.tabs.insert(qBound(0, index, int(target.tabs.size())), id);
        if (origin != destination) {
            if (source.active == id && !source.tabs.isEmpty()) {
                queue(origin, {{"action", "select"}, {"id", source.tabs.first()}});
            }
            queue(destination, {{"action", "select"}, {"id", id}});
        }
        closeEmptyViews();
        m_dirty = true;
    }

    void tearOut(HWND origin, const QString& id, const QPoint& point)
    {
        const auto* row = display(id);
        const auto view = m_views.find(origin);
        if (!row || m_tearOut || view == m_views.end() || !view->second.tabs.contains(id)) {
            return;
        }
        if (view->second.tabs.size() == 1) {
            SetWindowPos(frameWindow(origin), HWND_TOP, point.x() - scaleForWindow(origin, 110),
                         point.y() - scaleForWindow(origin, 22), 0, 0,
                         SWP_NOSIZE | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
            return;
        }
        const auto frame = windowRect(frameWindow(origin));
        QRect bounds(QPoint(point.x() - scaleForWindow(origin, 110), point.y() - scaleForWindow(origin, 22)),
                     frame.size());
        const auto area = automaticWindowArea(MonitorFromPoint({point.x(), point.y()}, MONITOR_DEFAULTTONEAREST),
                                              scaleForWindow(origin, AutoWindowInset));
        const auto* originDisplay = display(view->second.active);
        const bool alreadyPlaying = view->second.active == id;
        const auto videoSize = alreadyPlaying && (view->second.streamSizeFollowsDisplay || !validVideoSize(row->desktopSize)) ?
            view->second.streamSize : detachedVideoSize(row->desktopSize, originDisplay ? originDisplay->desktopSize : QSize(),
                                                       view->second.streamSize);
        const QSize caption(0, scaleForWindow(origin, TitleHeight));
        const auto available = (area ? bounds.size().boundedTo(area->maxSize) : bounds.size()) - caption;
        if (validVideoSize(videoSize) && !available.isEmpty()) {
            bounds.setSize(fitVideoSize(videoSize, available) + caption);
        }
        if (area) bounds = area->constrain(bounds);
        TearOut pending {origin, id, QUuid::createUuid().toString(QUuid::WithoutBraces), bounds, videoSize, Clock::now() + 25s};
        pending.preview = openPendingFrame(m_title, *row, bounds);
        m_tearOut = std::move(pending);
        startPendingWindow();

        // Load the source window's next tab while the detached process connects.
        const auto& source = view->second;
        if (m_tearOut && (source.requested == id || (alreadyPlaying && source.requested.isEmpty()))) {
            const auto index = source.tabs.indexOf(id);
            const auto neighbor = index + 1 < source.tabs.size() ? index + 1 : index - 1;
            m_tearOut->fallback = source.tabs.at(neighbor);
            queue(origin, {{"action", "select"}, {"id", m_tearOut->fallback}});
        }
    }

    void startPendingWindow()
    {
        if (!m_views.at(m_root).session) return;

        // The closing child can still be negotiating its first stream. Wait for its
        // control connection to close before starting another capture for this tab.
        if (m_closingDetachedProcess && WaitForSingleObject(m_closingDetachedProcess.get(), 0) == WAIT_TIMEOUT) {
            return;
        }
        m_closingDetachedProcess.reset();
        auto& pending = *m_tearOut;
        QProcess child;
        child.setProgram(QCoreApplication::applicationFilePath());
        child.setArguments({"stream", "--display-mode", "windowed", "--no-quit-after", "--", m_host.address.toString(), m_host.appName});
        auto env = QProcessEnvironment::systemEnvironment();
        env.insert(RootEnvironment, windowId(m_root));
        env.insert(SecretEnvironment, m_secret);
        env.insert(ParentEnvironment, QString::number(m_views.at(m_root).session));
        env.insert(TargetEnvironment, pending.tab);
        env.insert(VideoWidthEnvironment, QString::number(pending.videoSize.width()));
        env.insert(VideoHeightEnvironment, QString::number(pending.videoSize.height()));
        env.insert(TicketEnvironment, pending.ticket);
        env.insert(MouseModeEnvironment, QString::number(m_mouseSelection.mode));
        env.insert(LastAbsoluteModeEnvironment, QString::number(m_mouseSelection.lastAbsoluteMode));
        env.insert(HostUuidEnvironment, m_host.uuid);
        env.insert(HostHttpsPortEnvironment, QString::number(m_host.port));
        child.setProcessEnvironment(env);
        if (child.startDetached(&pending.pid)) {
            pending.process.reset(OpenProcess(SYNCHRONIZE, FALSE, DWORD(pending.pid)));
            pending.deadline = Clock::now() + 25s;
        }
        else {
            cancelPendingWindow(true);
        }
    }

    void dispatch(HWND sender, const QJsonObject& command)
    {
        const auto action = command.value("action").toString();
        const auto id = command.value("id").toString();
        if (action == "register") {
            if (!accepts(sender, command) || !IsWindow(sender) || !m_views.count(m_tearOut->origin) ||
                !m_views.at(m_tearOut->origin).tabs.contains(m_tearOut->tab) || id != m_tearOut->tab) {
                PostMessageW(sender, WM_CLOSE, 0, 0);
                return;
            }
            auto& pending = *m_tearOut;
            pending.video = sender;
            const HWND preview = pending.preview ? reinterpret_cast<HWND>(pending.preview->winId()) : nullptr;
            const bool maximized = preview && IsZoomed(preview);
            const QRect bounds = preview && !IsIconic(preview) && !maximized ? windowRect(preview) : pending.bounds;
            const QSize videoSize(command.value("video_width").toInt(), command.value("video_height").toInt());
            m_views.emplace(sender, View {quint32(command.value("session").toDouble()), id, {id}, videoSize, bounds, maximized});
        }
        else if (!m_views.count(sender)) {
            return;
        }
        else if (action == "gone" && sender != m_root) {
            if (m_tearOut && sender == m_tearOut->video) {
                cancelPendingWindow(true);
            }
            else {
                m_views.at(m_root).tabs.append(m_views.at(sender).tabs);
                m_views.erase(sender);
            }
        }
        else if (action == "select") {
            select(sender, id, command.value("preserve_error").toBool());
        }
        else if (action == "drop") {
            auto destination = asWindow(command.value("destination").toString());
            if (m_views.count(destination)) {
                moveTab(sender, destination, id, command.value("index").toInt());
            }
            else {
                tearOut(sender, id, {command.value("x").toInt(), command.value("y").toInt()});
            }
        }
        else if (action == "add" && m_canCreate) {
            m_refreshTask.reset();
            m_error.clear();
            run([](NvHTTP& http) {
                Reply result;
                const auto response = http.videoDisplayCommand({{"action", "create"}});
                result.success = ok(response);
                if (!result.success) {
                    result.error = translated("Could not create a virtual display.");
                }
                return result;
            }, [this](const Reply&) { m_refresh = Clock::now(); });
        }
        else if (action == "remove") {
            remove(id);
        }
        m_dirty = true;
    }

    HWND m_root;
    Host m_host;
    QString m_secret;
    StreamTitle m_title;
    std::map<HWND, View> m_views;
    std::vector<Display> m_displays;
    std::deque<std::pair<HWND, QJsonObject>> m_commands;
    std::deque<std::pair<HWND, QJsonObject>> m_windowCommands;
    std::shared_ptr<Background> m_task;
    std::shared_ptr<Background> m_refreshTask;
    Completion m_completion;
    HWND m_switchWindow = nullptr;
    std::optional<TearOut> m_tearOut;
    std::unique_ptr<void, decltype(&CloseHandle)> m_closingDetachedProcess {nullptr, &CloseHandle};
    Clock::time_point m_refresh {};
    QString m_error;
    quint64 m_revision = 0;
    bool m_canCreate = false;
    MouseSelection m_mouseSelection;
    quint64 m_mouseRevision = 1;
    bool m_dirty = true;
};

struct Tab
{
    QString id;
    QString label;
    bool removable = false;
};

HWND dropTarget(HWND group, const POINT& point)
{
    struct Search {
        HWND group;
        QPoint point;
        HWND video = nullptr;
    } search {group, {int(point.x), int(point.y)}};

    EnumWindows([](HWND frame, LPARAM context) -> BOOL {
        auto& search = *reinterpret_cast<Search*>(context);
        if (GetPropW(frame, GroupProperty) == search.group && IsWindowVisible(frame) && inTitleBar(frame, search.point)) {
            search.video = reinterpret_cast<HWND>(GetPropW(frame, VideoProperty));
            if (search.video) return FALSE;
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&search));
    return search.video;
}

class TabControls : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QString title READ title CONSTANT)
    Q_PROPERTY(QString hostName READ hostName CONSTANT)
    Q_PROPERTY(QVariantList tabs READ tabs NOTIFY tabsChanged)
    Q_PROPERTY(int selectedIndex READ selectedIndex NOTIFY selectionChanged)
    Q_PROPERTY(QString requestedTab READ requestedTab NOTIFY selectionChanged)
    Q_PROPERTY(bool menuAvailable READ menuAvailable NOTIFY menuAvailabilityChanged)
    Q_PROPERTY(bool canCreate READ canCreate NOTIFY canCreateChanged)
    Q_PROPERTY(bool dropHighlighted READ dropHighlighted NOTIFY dropHighlightChanged)
    Q_PROPERTY(QString notification READ notification NOTIFY notificationChanged)

public:
    TabControls(StreamTitle title, StreamingPreferences* preferences, std::function<void(QJsonObject)> command,
                std::function<bool(bool)> trackDrag, QObject* parent)
        : QObject(parent), m_title(std::move(title)), m_preferences(preferences),
          m_command(std::move(command)), m_trackDrag(std::move(trackDrag))
    {
        if (preferences) {
            connect(preferences, &StreamingPreferences::overlayMenuPositionChanged, this, &TabControls::menuAvailabilityChanged);
        }
    }

    QString title() const { return m_title.text(); }
    QString hostName() const { return m_title.host; }
    QVariantList tabs() const { return m_tabs; }
    int selectedIndex() const { return m_selectedIndex; }
    QString requestedTab() const { return m_requestedTab; }
    bool menuAvailable() const { return m_preferences && m_preferences->overlayMenuPosition != StreamingPreferences::OMP_DISABLED; }
    bool canCreate() const { return m_canCreate; }
    bool dropHighlighted() const { return m_dropHighlighted; }
    QString notification() const { return m_notification; }

    void setDropHighlighted(bool highlighted)
    {
        if (m_dropHighlighted == highlighted) return;
        m_dropHighlighted = highlighted;
        emit dropHighlightChanged();
    }

    void update(const QJsonObject& snapshot)
    {
        auto tabs = snapshot.value("rows").toArray().toVariantList();
        const bool refreshTabs = m_tabs != tabs;
        if (refreshTabs) {
            m_tabs = std::move(tabs);
        }
        const auto active = snapshot.value("active").toString();
        const auto current = std::find_if(m_tabs.cbegin(), m_tabs.cend(), [&](const QVariant& tab) {
            return tab.toMap().value("id").toString() == active;
        });
        const int index = current == m_tabs.cend() ? -1 : int(current - m_tabs.cbegin());
        const auto requested = snapshot.value("requested").toString();
        const bool refreshSelection = m_selectedIndex != index || m_requestedTab != requested;
        m_selectedIndex = index;
        m_requestedTab = requested;
        if (refreshTabs) emit tabsChanged();
        if (refreshTabs || refreshSelection) {
            emit selectionChanged();
        }
        const bool canCreate = snapshot.value("canCreate").toBool();
        if (m_canCreate != canCreate) {
            m_canCreate = canCreate;
            emit canCreateChanged();
        }
        const auto error = snapshot.value("error").toString();
        if (!error.isEmpty() && m_notification != error) {
            m_notification = error;
            emit notificationChanged();
        }
        else if (error.isEmpty()) {
            m_notification.clear();
        }
    }

    Q_INVOKABLE void select(const QString& id) { m_command({{"action", "select"}, {"id", id}}); }
    Q_INVOKABLE void remove(const QString& id) { m_command({{"action", "remove"}, {"id", id}}); }
    Q_INVOKABLE void add() { m_command({{"action", "add"}}); }
    Q_INVOKABLE void openMenu(int x, int y) { m_command({{"action", "menu"}, {"x", x}, {"y", y}}); }
    Q_INVOKABLE void drop(const QString& id, int index) { m_command({{"action", "drop"}, {"id", id}, {"index", index}}); }
    Q_INVOKABLE bool trackDrag(bool active) { return m_trackDrag && m_trackDrag(active); }
    Q_INVOKABLE QPoint pointerPosition() const { return QCursor::pos(); }

signals:
    void tabsChanged();
    void selectionChanged();
    void canCreateChanged();
    void menuAvailabilityChanged();
    void dropHighlightChanged();
    void notificationChanged();

private:
    StreamTitle m_title;
    StreamingPreferences* m_preferences;
    std::function<void(QJsonObject)> m_command;
    std::function<bool(bool)> m_trackDrag;
    QVariantList m_tabs;
    int m_selectedIndex = -1;
    QString m_requestedTab;
    bool m_canCreate = false;
    bool m_dropHighlighted = false;
    QString m_notification;
};

class MenuButtonImage : public QQuickImageProvider
{
public:
    MenuButtonImage() : QQuickImageProvider(QQuickImageProvider::Image) {}

    QImage requestImage(const QString& id, QSize* size, const QSize&) override
    {
        QImage image(96, 96, QImage::Format_ARGB32_Premultiplied);
        image.fill(Qt::transparent);
        QPainter painter(&image);
        OverlayMenuButton::paintButton(painter, image.rect(), id == QStringLiteral("highlighted"));
        painter.end();
        if (size) *size = image.size();
        return image;
    }
};

std::unique_ptr<QQuickView> makeVideoFrame(TabControls* controls, bool pending)
{
    auto frame = std::make_unique<QQuickView>();
    frame->setFlags(Qt::Window);
    frame->setTitle(controls->title() + QStringLiteral(" - Moonlight"));
    frame->setIcon(QIcon(QStringLiteral(":/res/moonlight.svg")));
    frame->setMinimumSize(QSize(380, 220));
    frame->setResizeMode(QQuickView::SizeRootObjectToView);
    frame->engine()->addImageProvider(QStringLiteral("stream-menu-button"), new MenuButtonImage);
    controls->setParent(frame.get());
    frame->rootContext()->setContextProperty(QStringLiteral("streamWindow"), frame.get());
    frame->rootContext()->setContextProperty(QStringLiteral("streamTabs"), controls);
    frame->rootContext()->setContextProperty(QStringLiteral("streamPending"), pending);
    frame->setSource(QUrl(QStringLiteral("qrc:/gui/StreamVideoFrame.qml")));
    if (frame->status() != QQuickView::Ready) {
        qWarning() << "Could not load the video title bar:" << frame->errors();
        return nullptr;
    }
    return frame;
}

std::unique_ptr<QQuickView> openPendingFrame(const StreamTitle& title, const Display& display, const QRect& bounds)
{
    auto* controls = new TabControls(title, nullptr, [](QJsonObject) {}, {}, nullptr);
    const QJsonArray rows {QJsonObject {{"id", display.id}, {"label", display.label}, {"remove", false}}};
    controls->update({{"rows", rows}, {"active", display.id}});
    auto frame = makeVideoFrame(controls, true);
    if (!frame) return nullptr;

    const auto native = reinterpret_cast<HWND>(frame->winId());
    // The loading frame is replaced at handoff. Only the real video window gets a taskbar button.
    const auto style = GetWindowLongPtrW(native, GWL_EXSTYLE);
    SetWindowLongPtrW(native, GWL_EXSTYLE, (style & ~WS_EX_APPWINDOW) | WS_EX_TOOLWINDOW);
    SetPropW(native, PendingProperty, native);
    SetWindowPos(native, HWND_TOP, bounds.x(), bounds.y(), bounds.width(), bounds.height(), SWP_NOACTIVATE);
    frame->show();
    return frame;
}

class Chrome : public QObject
{
public:
    Chrome(SDL_Window* sdl, HWND window, NvComputer* computer, const QString& appName,
           const DisplayTabSession& session, const QSize& streamSize, HWND root, QString secret,
           StreamingPreferences* preferences,
           std::function<void()> frameChanged, std::function<void(int, int)> streamSizeChanged,
           std::function<void(QPoint)> openMenu, std::function<bool(SDL_Keycode, bool)> shortcut,
           MouseSelection mouseSelection, std::function<void(MouseSelection)> mouseSelectionChanged)
        : m_sdl(sdl), m_window(window), m_root(root), m_secret(std::move(secret)),
          m_session(session), m_title{computer->name, appName},
          m_preferences(preferences), m_frameChanged(std::move(frameChanged)),
          m_streamSizeChanged(std::move(streamSizeChanged)), m_openMenu(std::move(openMenu)),
          m_shortcut(std::move(shortcut)), m_mouseSelectionChanged(std::move(mouseSelectionChanged)),
          m_streamSize(streamSize), m_keyboardCapture(window, SDL_GetWindowID(sdl))
    {
        if (m_window == m_root && session.id) {
            Host host;
            {
                QReadLocker lock(&computer->lock);
                host = {computer->activeAddress, computer->activeHttpsPort, computer->serverCert, computer->uuid, appName};
            }
            if (!host.address.isNull() && !host.certificate.isNull()) {
                m_group = std::make_unique<TabGroup>(window, std::move(host), session, streamSize, m_secret, m_title,
                                                     mouseSelection);
            }
        }
    }

    ~Chrome() override
    {
        trackDrag(false);
        KillTimer(m_window, UpdateTimer);
        RemovePropW(m_window, ControllerProperty);
        RemovePropW(m_window, FrameProperty);
        RemovePropW(m_window, GroupProperty);
        if (m_frame) {
            m_frame->removeEventFilter(this);
            m_frame->hide();
            // Defer Qt destruction until SDL's native child has finished WM_NCDESTROY.
            m_frame.release()->deleteLater();
        }
        if (m_window != m_root && IsWindow(m_root)) {
            sendLater(m_root, m_window, {{"group", m_secret}, {"action", "gone"}});
        }
    }

    void start(bool windowed, bool maximized, bool minimized)
    {
        m_startMaximized = maximized;
        m_startMinimized = minimized;
        SetPropW(m_window, GroupProperty, m_root);
        SetPropW(m_window, ControllerProperty, this);
        SetTimer(m_window, UpdateTimer, 80, nullptr);
        if (m_window != m_root) {
            QJsonObject registration {{"group", m_secret}, {"action", "register"}, {"id", m_session.device},
                                      {"ticket", qEnvironmentVariable(TicketEnvironment)}, {"session", double(m_session.id)},
                                      {"video_width", m_streamSize.width()}, {"video_height", m_streamSize.height()}};
            if (!m_session.id || !send(m_root, m_window, registration)) {
                PostMessageW(m_window, WM_CLOSE, 0, 0);
            }
        }
        else if (windowed) {
            showFrame();
        }
    }

    void updateSession(const DisplayTabSession& session, const QSize& size)
    {
        m_session = session;
        ++m_sessionRevision;
        if (m_group) {
            m_group->updateSession(m_window, session.id, session.device, size, m_sessionRevision);
        }
        else if (m_window != m_root) {
            m_received.reset();
            m_pendingSession = QJsonObject {{"group", m_secret}, {"action", "bind_session"},
                                            {"session", double(session.id)}, {"id", session.device},
                                            {"video_width", size.width()}, {"video_height", size.height()},
                                            {"session_revision", double(m_sessionRevision)}};
            sendPendingSession();
        }
        queueTick();
    }

    void reportMouseSelection(MouseSelection selection)
    {
        QJsonObject command {{"group", m_secret}, {"action", "mouse_selection"}, {"mouse_mode", int(selection.mode)},
                             {"last_absolute_mode", int(selection.lastAbsoluteMode)}};
        if (m_group) {
            m_group->queue(m_window, command);
        }
        else if (m_window != m_root) {
            m_pendingMouseSelection = std::move(command);
        }
        queueTick();
    }

    void showFrame()
    {
        if (!m_embedded && !openFrame(false)) {
            SDL_ShowWindow(m_sdl);
            if (m_startMaximized) SDL_MaximizeWindow(m_sdl);
            if (m_startMinimized) SDL_MinimizeWindow(m_sdl);
        }
    }

    bool setFullscreen(bool fullscreen)
    {
        if (!m_embedded) {
            return fullscreen && openFrame(true) && m_frameChrome->isFullscreen();
        }

        if (fullscreen) trackDrag(false);
        if (!m_frameChrome->setFullscreen(fullscreen, m_startMaximized || m_restoreMaximized)) {
            qWarning() << "Could not change the streaming window fullscreen state";
            return false;
        }

        const auto frame = reinterpret_cast<HWND>(m_frame->winId());
        if (fullscreen) SetPropW(frame, FullscreenProperty, frame);
        else RemovePropW(frame, FullscreenProperty);
        layoutVideo();
        queueFrameChanged();
        if (GetForegroundWindow() == frame) SetFocus(m_window);
        return true;
    }

    bool fullscreen() const { return m_embedded && m_frameChrome->isFullscreen(); }
    bool framed() const { return m_embedded; }
    QWindow* frame() const { return m_embedded ? m_frame.get() : nullptr; }

    void applyPendingVideoFit()
    {
        if (std::exchange(m_pendingVideoFit, false) && m_embedded) {
            fitFrameToVideo(m_streamSize);
        }
    }

    QRect videoRect() const
    {
        POINT origin {};
        RECT rect {};
        if (!m_embedded || !GetClientRect(m_window, &rect) || !ClientToScreen(m_window, &origin)) return {};
        return {int(origin.x), int(origin.y), int(rect.right), int(rect.bottom)};
    }

    bool frameHidden() const
    {
        const auto frame = reinterpret_cast<HWND>(GetPropW(m_window, FrameProperty));
        return frame && (IsIconic(frame) || !IsWindowVisible(frame));
    }

    void minimize() const
    {
        PostMessageW(frameWindow(m_window), WM_SYSCOMMAND, SC_MINIMIZE, 0);
    }

    bool keyboardGrabActive() const { return m_keyboardCapture.active(); }

    bool setKeyboardGrab(bool grab)
    {
        if (grab && m_embedded) {
            return m_keyboardCapture.start();
        }
        m_keyboardCapture.stop();
        return false;
    }

    bool relativeMouseCaptureActive() const { return m_relativeMouse.active(); }

    void setRelativeMouseCapture(bool active)
    {
        m_resumeRelativeMouse = active && m_embedded;
        if (!active) {
            m_relativeMouse.stop();
        }
        else if (m_embedded && GetForegroundWindow() == frameWindow(m_window)) {
            SetFocus(m_window);
            m_resumeRelativeMouse = !m_relativeMouse.start(m_sdl, m_window);
        }
    }

    std::optional<LRESULT> handle(UINT message, WPARAM wParam, LPARAM lParam)
    {
        if (message == WM_KILLFOCUS && m_embedded) {
            setVideoKeyboardFocus(false);
        }
        else if (message == WM_SETFOCUS && m_embedded) {
            setVideoKeyboardFocus(true);
        }
        else if (message == WM_SETCURSOR && m_relativeMouse.active() && LOWORD(lParam) == HTCLIENT) {
            SetCursor(nullptr);
            return TRUE;
        }
        else if (message == WM_INPUT && GET_RAWINPUT_CODE_WPARAM(wParam) == RIM_INPUT) {
            m_relativeMouse.readMotion(reinterpret_cast<HRAWINPUT>(lParam));
        }

        if (message == WM_COPYDATA) {
            const auto data = receive(lParam);
            const auto sender = reinterpret_cast<HWND>(wParam);
            if (m_group && m_group->accepts(sender, data)) {
                m_group->queue(sender, data);
                queueTick();
                return TRUE;
            }
            if (m_window != m_root && sender == m_root && data.value("group").toString() == m_secret &&
                data.value("action").toString() == "snapshot") {
                const auto revision = data.value("revision").toDouble();
                if (revision > m_receivedRevision &&
                    quint64(data.value("session_revision").toInteger()) == m_sessionRevision) {
                    m_receivedRevision = revision;
                    m_received = data;
                    queueTick();
                }
                return TRUE;
            }
        }
        else if (message == TabDragHover) {
            const auto sender = reinterpret_cast<HWND>(wParam);
            if (m_controls && (sender == m_hoverSource || GetPropW(sender, GroupProperty) == m_root)) {
                if (lParam || m_hoverSource == sender) {
                    m_hoverSource = lParam ? sender : nullptr;
                    m_controls->setDropHighlighted(lParam != 0);
                }
            }
            return 0;
        }
        else if (message == TabNetworkDone && m_group) {
            queueTick();
            return 0;
        }
        else if (message == WM_LBUTTONDOWN && m_embedded && GetFocus() != m_window) {
            SetFocus(m_window);
        }
        else if (message == WM_TIMER && wParam == UpdateTimer) {
            tick();
            return 0;
        }
        return std::nullopt;
    }

protected:
    bool eventFilter(QObject* sender, QEvent* event) override
    {
        if (sender == m_frame.get()) {
            if (event->type() == QEvent::Close) {
                event->ignore();
                PostMessageW(m_window, WM_CLOSE, 0, 0);
                return true;
            }
            if ((event->type() == QEvent::KeyPress || event->type() == QEvent::ShortcutOverride) && m_shortcut) {
                const auto* key = static_cast<QKeyEvent*>(event);
                constexpr auto required = Qt::ControlModifier | Qt::AltModifier | Qt::ShiftModifier;
                if ((key->modifiers() & required) == required && key->key() >= Qt::Key_A && key->key() <= Qt::Key_Z) {
                    const bool trigger = event->type() == QEvent::KeyPress && !key->isAutoRepeat();
                    if (m_shortcut(SDL_Keycode(SDLK_a + key->key() - Qt::Key_A), trigger)) {
                        event->accept();
                        return true;
                    }
                }
            }
        }
        return QObject::eventFilter(sender, event);
    }

private:
    void setVideoKeyboardFocus(bool focused)
    {
        if (m_videoKeyboardFocused == focused) {
            return;
        }
        m_videoKeyboardFocused = focused;
        if (focused) {
            if (m_resumeRelativeMouse) {
                m_resumeRelativeMouse = !m_relativeMouse.start(m_sdl, m_window);
            }
        } else {
            m_keyboardCapture.stop();
            if (m_relativeMouse.active()) {
                m_resumeRelativeMouse = fullscreen();
                m_relativeMouse.stop();
            }
#if SDL_VERSION_ATLEAST(2, 24, 0)
            // The Win32 SDL backend only observes foreground changes for top-level HWNDs.
            SDL_ResetKeyboard();
#endif
        }

        SDL_Event event {};
        event.type = SDL_WINDOWEVENT;
        event.window.windowID = SDL_GetWindowID(m_sdl);
        event.window.event = focused ? SDL_WINDOWEVENT_FOCUS_GAINED : SDL_WINDOWEVENT_FOCUS_LOST;
        event.window.data1 = StreamWindowNativeKeyboardFocus;
        SDL_PushEvent(&event);
    }

    bool openFrame(bool fullscreen)
    {
        const auto bounds = windowRect(m_window);
        const bool firstFrame = !m_frame;
        if (firstFrame) {
            m_controls = new TabControls(m_title, m_preferences, [this](QJsonObject command) {
                dispatch(std::move(command));
            }, [this](bool active) { return trackDrag(active); }, nullptr);
            m_frame = makeVideoFrame(m_controls, false);
            m_frameChrome = m_frame ? m_frame->rootObject()->findChild<WindowsWindowChrome*>() : nullptr;
            if (!m_frameChrome) {
                m_frame.reset();
                m_controls = nullptr;
                return false;
            }
            m_frame->installEventFilter(this);
            connect(m_frame.get(), &QWindow::widthChanged, this, [this] { layoutVideo(); });
            connect(m_frame.get(), &QWindow::heightChanged, this, [this] { layoutVideo(); });
            connect(m_frame.get(), &QWindow::xChanged, this, &Chrome::queueFrameChanged);
            connect(m_frame.get(), &QWindow::yChanged, this, &Chrome::queueFrameChanged);
            connect(m_frame.get(), &QWindow::activeChanged, this, [this] {
                if (m_embedded) {
                    setVideoKeyboardFocus(GetFocus() == m_window &&
                                          GetForegroundWindow() == frameWindow(m_window));
                }
                queueFrameChanged();
            });
            connect(m_frame.get(), &QWindow::screenChanged, this, [this] {
                layoutVideo();
                queueFrameChanged();
            });
            connect(m_frame.get(), &QWindow::visibilityChanged, this, [this](QWindow::Visibility visibility) {
                queueFrameChanged();
                if (m_embedded && (visibility == QWindow::Minimized) != m_minimized) {
                    m_minimized = visibility == QWindow::Minimized;
                    SDL_Event event {};
                    event.type = SDL_WINDOWEVENT;
                    event.window.windowID = SDL_GetWindowID(m_sdl);
                    event.window.event = m_minimized ? SDL_WINDOWEVENT_MINIMIZED : SDL_WINDOWEVENT_RESTORED;
                    SDL_PushEvent(&event);
                }
            });
        }

        const HWND frame = reinterpret_cast<HWND>(m_frame->winId());
        if (firstFrame) {
            const auto style = GetWindowLongPtrW(frame, GWL_EXSTYLE);
            SetWindowLongPtrW(frame, GWL_EXSTYLE, (style & ~WS_EX_TOOLWINDOW) | WS_EX_APPWINDOW);
        }
        SetWindowLongPtrW(frame, GWL_STYLE, GetWindowLongPtrW(frame, GWL_STYLE) | WS_CLIPCHILDREN);
        SetPropW(frame, GroupProperty, m_root);
        SetPropW(frame, VideoProperty, m_window);
        const auto placement = m_restoreFrame.isValid() ? m_restoreFrame : bounds.adjusted(0, 0, 0, scaleForWindow(m_window, TitleHeight));
        SetWindowPos(frame, nullptr, placement.x(), placement.y(), placement.width(), placement.height(),
                     SWP_NOZORDER | SWP_NOACTIVATE);

        if (firstFrame && validVideoSize(m_streamSize)) {
            // Match the negotiated video before showing the frame. The old SDL
            // border and title bar are not part of its usable video area.
            const QSize caption(0, scaleForWindow(frame, TitleHeight));
            const QSize videoArea = m_restoreFrame.isValid() ? placement.size() - caption : windowClientSize(m_window);
            fitFrameToVideo(m_streamSize, videoArea);
        }

        // The SDL video renderer retains its original HWND and swap chain target.
        const auto originalStyle = GetWindowLongPtrW(m_window, GWL_STYLE) & ~(WS_MINIMIZE | WS_MAXIMIZE);
        SetWindowLongPtrW(m_window, GWL_STYLE, (originalStyle & ~(WS_POPUP | WS_OVERLAPPEDWINDOW)) | WS_CHILD);
        SetLastError(ERROR_SUCCESS);
        if (!SetParent(m_window, frame) && GetLastError() != ERROR_SUCCESS) {
            qWarning() << "Could not attach the video surface to its frame:" << GetLastError();
            SetWindowLongPtrW(m_window, GWL_STYLE, originalStyle);
            m_frame.reset();
            m_frameChrome = nullptr;
            m_controls = nullptr;
            return false;
        }
        SetPropW(m_window, FrameProperty, frame);
        m_embedded = true;
        m_videoSize = {};
        layoutVideo(SWP_FRAMECHANGED);
        m_controls->update(m_state);
        if (fullscreen && setFullscreen(true)) {
            m_frame->show();
        }
        else if (m_startMinimized && firstFrame) {
            m_frame->showMinimized();
        }
        else if ((firstFrame && m_startMaximized) || m_restoreMaximized) {
            m_frame->showMaximized();
        }
        else {
            m_frame->show();
        }
        SDL_ShowWindow(m_sdl);
        if (!IsIconic(frame)) {
            SetForegroundWindow(frame);
            SetFocus(m_window);
        }
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "Qt video title bar mounted (SDL video HWND preserved)");
        return true;
    }

    void layoutVideo(UINT flags = 0)
    {
        if (!m_embedded) return;
        const auto frame = reinterpret_cast<HWND>(m_frame->winId());
        if (IsIconic(frame)) return;
        const int top = fullscreen() ? 0 : scaleForWindow(frame, TitleHeight);
        const auto size = windowClientSize(frame) - QSize(0, top);
        if (size.isEmpty() || (m_videoSize == size && m_videoTop == top && !flags)) return;
        m_videoSize = size;
        m_videoTop = top;
        SetWindowPos(m_window, nullptr, 0, top, size.width(), size.height(),
                     SWP_NOZORDER | SWP_NOACTIVATE | flags);
        queueFrameChanged();
    }

    void queueFrameChanged()
    {
        m_relativeMouse.refreshBounds();
        if (!m_embedded || !m_frameChanged || m_frameChangeQueued) return;
        m_frameChangeQueued = true;
        QMetaObject::invokeMethod(this, [this] {
            m_frameChangeQueued = false;
            if (m_embedded) m_frameChanged();
        }, Qt::QueuedConnection);
    }

    bool trackDrag(bool active)
    {
        POINT point {};
        HWND target = active && GetCursorPos(&point) ? dropTarget(m_root, point) : nullptr;
        if (target == m_window) target = nullptr;
        if (target != m_dragTarget) {
            if (m_dragTarget) PostMessageW(m_dragTarget, TabDragHover, reinterpret_cast<WPARAM>(m_window), FALSE);
            m_dragTarget = target;
            if (target) PostMessageW(target, TabDragHover, reinterpret_cast<WPARAM>(m_window), TRUE);
        }
        return target != nullptr;
    }

    void queueTick()
    {
        if (m_tickQueued) return;
        m_tickQueued = true;
        QMetaObject::invokeMethod(this, [this] {
            m_tickQueued = false;
            tick();
        }, Qt::QueuedConnection);
    }

    void tick()
    {
        if (m_group) {
            m_group->tick();
            m_state = m_group->snapshot(m_root);
        }
        else if (m_window != m_root) {
            if (!IsWindow(m_root) || GetPropW(m_root, GroupProperty) != m_root) {
                PostMessageW(m_window, WM_CLOSE, 0, 0);
                return;
            }
            sendPendingSession();
            if (m_received) {
                m_state = std::exchange(m_received, {}).value();
                if (!m_announced) {
                    m_announced = true;
                    m_restoreFrame = {m_state.value("x").toInt(), m_state.value("y").toInt(),
                                      m_state.value("width").toInt(), m_state.value("height").toInt()};
                    m_restoreMaximized = m_state.value("maximized").toBool();
                    showFrame();
                }
            }
        }
        if (m_pendingMouseSelection && m_announced && send(m_root, m_window, *m_pendingMouseSelection)) {
            m_pendingMouseSelection.reset();
        }
        const auto mouseRevision = m_state.value("mouse_revision").toDouble();
        if (!m_pendingMouseSelection && mouseRevision > m_seenMouseRevision) {
            m_seenMouseRevision = mouseRevision;
            if (const auto selection = decodeMouseSelection(m_state.value("mouse_mode").toInt(-1),
                                                            m_state.value("last_absolute_mode").toInt(-1))) {
                if (m_mouseSelectionChanged) m_mouseSelectionChanged(*selection);
            }
        }
        if (m_controls) m_controls->update(m_state);
        const QSize size(m_state.value("video_width").toInt(), m_state.value("video_height").toInt());
        if (m_session.id && quint64(m_state.value("session_revision").toInteger()) == m_sessionRevision &&
            validVideoSize(size) && size != m_streamSize) {
            m_streamSize = size;
            m_pendingVideoFit = m_embedded;
            if (m_streamSizeChanged) m_streamSizeChanged(size.width(), size.height());
        }
    }

    bool sendPendingSession()
    {
        if (m_pendingSession && !send(m_root, m_window, *m_pendingSession)) return false;
        m_pendingSession.reset();
        return true;
    }

    void fitFrameToVideo(const QSize& videoSize, const QSize& initialVideoArea = {})
    {
        const auto nativeFrame = reinterpret_cast<HWND>(m_frame->winId());
        if (fullscreen() || IsZoomed(nativeFrame) || IsIconic(nativeFrame)) return;
        const auto area = automaticWindowArea(MonitorFromWindow(nativeFrame, MONITOR_DEFAULTTONEAREST),
                                              scaleForWindow(nativeFrame, AutoWindowInset));
        if (!area) return;

        const QSize caption(0, scaleForWindow(nativeFrame, TitleHeight));
        const auto workVideoArea = area->maxSize - caption;
        if (workVideoArea.isEmpty()) return;

        const auto currentVideoArea = windowClientSize(nativeFrame) - caption;
        if (!initialVideoArea.isEmpty()) {
            m_preferredVideoArea = initialVideoArea;
        }
        else if (!currentVideoArea.isEmpty() && currentVideoArea != m_lastFittedVideoArea) {
            // A user resize becomes the new reference. Keep that reference across
            // automatic changes so alternating aspect ratios does not shrink it.
            m_preferredVideoArea = currentVideoArea;
        }
        const QSize available = m_preferredVideoArea.isEmpty() ? workVideoArea : workVideoArea.boundedTo(m_preferredVideoArea);
        const auto placement = area->constrain({windowRect(nativeFrame).topLeft(), fitVideoSize(videoSize, available) + caption});
        if (SetWindowPos(nativeFrame, nullptr, placement.x(), placement.y(), placement.width(), placement.height(),
                         SWP_NOZORDER | SWP_NOACTIVATE)) {
            m_lastFittedVideoArea = windowClientSize(nativeFrame) - caption;
        }
    }

    void dispatch(QJsonObject command)
    {
        const auto action = command.value("action").toString();
        if (action == "menu") {
            if (m_embedded && m_openMenu) m_openMenu({command.value("x").toInt(), command.value("y").toInt()});
            return;
        }
        if (action == "drop") {
            trackDrag(false);
            POINT point {};
            GetCursorPos(&point);
            // The game's floating controls can be above its frame in the desktop hit test.
            // Match the registered video title bars themselves, in native Z order.
            const HWND target = dropTarget(m_root, point);
            command["destination"] = windowId(target);
            const int index = command.value("index").toInt(-1);
            command["index"] = target == m_window && index >= 0 ? index : 256;
            command["x"] = int(point.x);
            command["y"] = int(point.y);
        }
        if (action == "select" && m_embedded) SetFocus(m_window);
        command["group"] = m_secret;
        if (m_group) {
            m_group->queue(m_window, std::move(command));
            queueTick();
        }
        else if (m_window != m_root && sendPendingSession()) {
            if (action == "drop") sendLater(m_root, m_window, std::move(command));
            else send(m_root, m_window, command);
        }
    }

    SDL_Window* m_sdl;
    HWND m_window;
    HWND m_root;
    QString m_secret;
    DisplayTabSession m_session;
    quint64 m_sessionRevision = 0;
    std::optional<QJsonObject> m_pendingSession;
    StreamTitle m_title;
    StreamingPreferences* m_preferences;
    std::function<void()> m_frameChanged;
    std::function<void(int, int)> m_streamSizeChanged;
    std::function<void(QPoint)> m_openMenu;
    std::function<bool(SDL_Keycode, bool)> m_shortcut;
    std::function<void(MouseSelection)> m_mouseSelectionChanged;
    std::optional<QJsonObject> m_pendingMouseSelection;
    double m_seenMouseRevision = 0;
    QSize m_streamSize;
    std::unique_ptr<TabGroup> m_group;
    std::optional<QJsonObject> m_received;
    QJsonObject m_state;
    double m_receivedRevision = 0;
    std::unique_ptr<QQuickView> m_frame;
    TabControls* m_controls = nullptr;
    WindowsWindowChrome* m_frameChrome = nullptr;
    QRect m_restoreFrame;
    HWND m_dragTarget = nullptr;
    HWND m_hoverSource = nullptr;
    QSize m_videoSize;
    QSize m_preferredVideoArea;
    QSize m_lastFittedVideoArea;
    int m_videoTop = 0;
    WinRelativeMouseCapture m_relativeMouse;
    WinShortcutCapture m_keyboardCapture;
    bool m_videoKeyboardFocused = false;
    bool m_resumeRelativeMouse = false;
    bool m_embedded = false;
    bool m_announced = false;
    bool m_startMaximized = false;
    bool m_startMinimized = false;
    bool m_restoreMaximized = false;
    bool m_minimized = false;
    bool m_frameChangeQueued = false;
    bool m_pendingVideoFit = false;
    bool m_tickQueued = false;
};

LRESULT CALLBACK procedure(HWND window, UINT message, WPARAM wParam, LPARAM lParam, UINT_PTR id, DWORD_PTR reference)
{
    auto* chrome = reinterpret_cast<Chrome*>(reference);
    if (message == WM_NCDESTROY) {
        RemoveWindowSubclass(window, procedure, id);
        delete chrome;
    }
    else if (const auto handled = chrome->handle(message, wParam, lParam)) {
        return *handled;
    }
    return DefSubclassProc(window, message, wParam, lParam);
}

HWND nativeVideoWindow(SDL_Window* window)
{
    SDL_SysWMinfo info {};
    SDL_VERSION(&info.version);
    return window && SDL_GetWindowWMInfo(window, &info) && info.subsystem == SDL_SYSWM_WINDOWS ?
        info.info.win.window : nullptr;
}

Chrome* windowChrome(SDL_Window* window)
{
    const HWND native = nativeVideoWindow(window);
    return native ? reinterpret_cast<Chrome*>(GetPropW(native, ControllerProperty)) : nullptr;
}
} // namespace

bool isDetachedStreamWindow()
{
    return streamWindowParentSession() != 0 && !qEnvironmentVariableIsEmpty(RootEnvironment) &&
           !qEnvironmentVariableIsEmpty(TargetEnvironment) && !qEnvironmentVariableIsEmpty(SecretEnvironment);
}

quint32 streamWindowParentSession()
{
    const auto initialParent = qEnvironmentVariable(ParentEnvironment).toUInt();
    if (initialParent) {
        // An already-open detached window needs the parent's current session when it reconnects.
        const auto root = asWindow(qEnvironmentVariable(RootEnvironment));
        if (root && GetPropW(root, GroupProperty) == root) {
            const auto parent = quint32(reinterpret_cast<quintptr>(GetPropW(root, SessionProperty)));
            if (parent) return parent;
        }
    }
    return initialParent;
}

QString streamWindowDetachedTarget()
{
    return qEnvironmentVariable(TargetEnvironment);
}

QSize streamWindowDetachedVideoSize()
{
    const QSize size(qEnvironmentVariableIntValue(VideoWidthEnvironment), qEnvironmentVariableIntValue(VideoHeightEnvironment));
    return isDetachedStreamWindow() && validVideoSize(size) ? size : QSize();
}

std::optional<MouseSelection> streamWindowInitialMouseSelection()
{
    if (!isDetachedStreamWindow()) {
        return {};
    }
    bool modeOk = false;
    bool lastModeOk = false;
    const int mode = qEnvironmentVariableIntValue(MouseModeEnvironment, &modeOk);
    const int lastMode = qEnvironmentVariableIntValue(LastAbsoluteModeEnvironment, &lastModeOk);
    return modeOk && lastModeOk ? decodeMouseSelection(mode, lastMode) : std::nullopt;
}

void reportStreamWindowMouseSelection(SDL_Window* window, MouseSelection selection)
{
    if (auto* chrome = windowChrome(window)) chrome->reportMouseSelection(selection);
}

QString streamWindowHostUuid()
{
    return qEnvironmentVariable(HostUuidEnvironment);
}

quint16 streamWindowHostHttpsPort()
{
    return qEnvironmentVariable(HostHttpsPortEnvironment).toUShort();
}

void attachStreamWindowTabs(SDL_Window* window, NvComputer* computer, const QString& appName,
                            const DisplayTabSession& session, const QSize& streamSize,
                            bool windowed, bool maximized, bool minimized,
                            StreamingPreferences* preferences, std::function<void()> frameChanged,
                            std::function<void(int, int)> streamSizeChanged, std::function<void(QPoint)> openMenu,
                            std::function<bool(SDL_Keycode, bool)> shortcut,
                            MouseSelection mouseSelection, std::function<void(MouseSelection)> mouseSelectionChanged)
{
    const HWND native = nativeVideoWindow(window);
    if (!computer || !native) return;
    const bool detached = isDetachedStreamWindow();
    const HWND root = detached ? asWindow(qEnvironmentVariable(RootEnvironment)) : native;
    const QString secret = detached ? qEnvironmentVariable(SecretEnvironment) : QUuid::createUuid().toString(QUuid::WithoutBraces);
    auto chrome = std::make_unique<Chrome>(window, native, computer, appName, session, streamSize, root, secret,
                                           preferences, std::move(frameChanged), std::move(streamSizeChanged),
                                           std::move(openMenu), std::move(shortcut), mouseSelection,
                                           std::move(mouseSelectionChanged));
    if (SetWindowSubclass(native, procedure, 1, reinterpret_cast<DWORD_PTR>(chrome.get()))) {
        chrome.release()->start(windowed, maximized, minimized);
    }
    else if (detached) {
        PostMessageW(native, WM_CLOSE, 0, 0);
    }
    else if (windowed) {
        SDL_ShowWindow(window);
    }
}

void updateStreamWindowTabSession(SDL_Window* window, const DisplayTabSession& session, const QSize& streamSize)
{
    if (auto* chrome = windowChrome(window)) chrome->updateSession(session, streamSize);
}

void showStreamWindowFrame(SDL_Window* window)
{
    if (auto* chrome = windowChrome(window)) chrome->showFrame();
}

void closeStreamWindowTransients(SDL_Window* window)
{
    auto* frame = qobject_cast<QQuickView*>(streamWindowFrame(window));
    if (frame && frame->rootObject()) {
        QMetaObject::invokeMethod(frame->rootObject(), "prepareForTeardown", Qt::DirectConnection);
    }
}

bool setStreamWindowFrameFullscreen(SDL_Window* window, bool fullscreen)
{
    if (auto* chrome = windowChrome(window)) return chrome->setFullscreen(fullscreen);
    return false;
}

bool streamWindowFrameFullscreen(SDL_Window* window)
{
    const auto* chrome = windowChrome(window);
    return chrome && chrome->fullscreen();
}

QWindow* streamWindowFrame(SDL_Window* window)
{
    const auto* chrome = windowChrome(window);
    return chrome ? chrome->frame() : nullptr;
}

QRect streamWindowVideoRect(SDL_Window* window)
{
    const auto* chrome = windowChrome(window);
    return chrome ? chrome->videoRect() : QRect {};
}

bool streamWindowHasFrame(SDL_Window* window)
{
    return streamWindowFrame(window) != nullptr;
}

void applyStreamWindowPendingVideoFit(SDL_Window* window)
{
    if (auto* chrome = windowChrome(window)) chrome->applyPendingVideoFit();
}

bool streamWindowFrameHidden(SDL_Window* window)
{
    const auto* chrome = windowChrome(window);
    return chrome && chrome->frameHidden();
}

bool minimizeStreamWindowFrame(SDL_Window* window)
{
    const auto* chrome = windowChrome(window);
    if (!chrome || !chrome->framed()) return false;
    chrome->minimize();
    return true;
}

bool setStreamWindowKeyboardGrab(SDL_Window* window, bool grab)
{
    auto* chrome = windowChrome(window);
    return chrome && chrome->setKeyboardGrab(grab);
}

bool streamWindowKeyboardGrabActive(SDL_Window* window)
{
    const auto* chrome = windowChrome(window);
    return chrome && chrome->keyboardGrabActive();
}

void setStreamWindowRelativeMouseCapture(SDL_Window* window, bool active)
{
    if (auto* chrome = windowChrome(window)) chrome->setRelativeMouseCapture(active);
}

bool streamWindowRelativeMouseCaptureActive(SDL_Window* window)
{
    const auto* chrome = windowChrome(window);
    return chrome && chrome->relativeMouseCaptureActive();
}

#include "streamwindowtabs.moc"
