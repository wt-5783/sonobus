// SPDX-License-Identifier: GPLv3-or-later WITH Appstore-exception

#include "LinuxSystemTray.h"

#if JUCE_LINUX && defined (SONOBUS_USE_LINUX_TRAY)

#include <BinaryData.h>

#include <poll.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>

#include <systemd/sd-bus.h>

#include <algorithm>
#include <cstring>

namespace juce
{

namespace
{
constexpr const char* kSniPath = "/StatusNotifierItem";
constexpr const char* kSniIfaceKde = "org.kde.StatusNotifierItem";
constexpr const char* kSniIfaceFdo = "org.freedesktop.StatusNotifierItem";

constexpr const char* kWatcherNameKde = "org.kde.StatusNotifierWatcher";
constexpr const char* kWatcherNameFdo = "org.freedesktop.StatusNotifierWatcher";
constexpr const char* kWatcherPath = "/StatusNotifierWatcher";

constexpr const char* kMenuPath = "/MenuBar";
constexpr const char* kMenuIface = "com.canonical.dbusmenu";

constexpr const char* kCtrlBusName = "net.sonobus.TrayControl";
constexpr const char* kCtrlPath = "/TrayControl";
constexpr const char* kCtrlIface = "net.sonobus.TrayControl";

std::vector<uint8_t> renderTrayIconArgb32 (int size, Colour badgeColour)
{
    Image base = ImageFileFormat::loadFrom (BinaryData::sonobus_logo_96_png,
                                            BinaryData::sonobus_logo_96_pngSize);

    Image canvas (Image::ARGB, size, size, true);
    {
        Graphics g (canvas);
        g.setImageResamplingQuality (Graphics::highResamplingQuality);

        if (base.isValid())
        {
            const float pad = size * 0.04f;
            g.drawImageWithin (base,
                               roundToInt (pad),
                               roundToInt (pad),
                               roundToInt (size - 2.0f * pad),
                               roundToInt (size - 2.0f * pad),
                               RectanglePlacement::centred,
                               false);
        }
        else
        {
            g.setColour (Colour (0xff2b7de9));
            g.fillEllipse (2.0f, 2.0f, static_cast<float> (size - 4), static_cast<float> (size - 4));
        }

        // Subtle live status badge in the bottom-right corner
        const float dotDiameter = size * 0.30f;
        const float ringThickness = std::max (2.0f, size * 0.055f);
        const float cx = size - dotDiameter * 0.55f - 1.0f;
        const float cy = size - dotDiameter * 0.55f - 1.0f;
        const float outerR = dotDiameter * 0.5f + ringThickness;
        const float innerR = dotDiameter * 0.5f;

        g.setColour (Colour (0xee121417));
        g.fillEllipse (cx - outerR, cy - outerR, outerR * 2.0f, outerR * 2.0f);

        g.setColour (badgeColour);
        g.fillEllipse (cx - innerR, cy - innerR, innerR * 2.0f, innerR * 2.0f);
    }

    std::vector<uint8_t> argb (static_cast<size_t> (size) * static_cast<size_t> (size) * 4u, 0u);
    for (int y = 0; y < size; ++y)
    {
        for (int x = 0; x < size; ++x)
        {
            const Colour c = canvas.getPixelAt (x, y);
            const size_t offset = (static_cast<size_t> (y) * static_cast<size_t> (size) + static_cast<size_t> (x)) * 4u;
            argb[offset + 0] = c.getAlpha();
            argb[offset + 1] = c.getRed();
            argb[offset + 2] = c.getGreen();
            argb[offset + 3] = c.getBlue();
        }
    }
    return argb;
}

bool busNameHasOwner (sd_bus* bus, const char* name)
{
    if (bus == nullptr || name == nullptr)
        return false;

    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message* reply = nullptr;
    int r = sd_bus_call_method (bus,
                                "org.freedesktop.DBus",
                                "/org/freedesktop/DBus",
                                "org.freedesktop.DBus",
                                "NameHasOwner",
                                &err,
                                &reply,
                                "s",
                                name);
    int hasOwner = 0;
    if (r >= 0 && reply != nullptr)
        sd_bus_message_read (reply, "b", &hasOwner);

    sd_bus_error_free (&err);
    sd_bus_message_unref (reply);
    return hasOwner != 0;
}

int appendStringDictEntry (sd_bus_message* m, const char* key, const char* value)
{
    int r = sd_bus_message_open_container (m, 'e', "sv");
    if (r < 0) return r;
    r = sd_bus_message_append (m, "s", key);
    if (r < 0) return r;
    r = sd_bus_message_open_container (m, 'v', "s");
    if (r < 0) return r;
    r = sd_bus_message_append (m, "s", value);
    if (r < 0) return r;
    r = sd_bus_message_close_container (m);
    if (r < 0) return r;
    return sd_bus_message_close_container (m);
}

int appendBoolDictEntry (sd_bus_message* m, const char* key, bool value)
{
    int r = sd_bus_message_open_container (m, 'e', "sv");
    if (r < 0) return r;
    r = sd_bus_message_append (m, "s", key);
    if (r < 0) return r;
    r = sd_bus_message_open_container (m, 'v', "b");
    if (r < 0) return r;
    int b = value ? 1 : 0;
    r = sd_bus_message_append (m, "b", b);
    if (r < 0) return r;
    r = sd_bus_message_close_container (m);
    if (r < 0) return r;
    return sd_bus_message_close_container (m);
}

} // namespace

//==============================================================================
bool LinuxSystemTray::activateExistingInstance (const String& url)
{
    sd_bus* bus = nullptr;
    if (sd_bus_open_user (&bus) < 0 || bus == nullptr)
        return false;

    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message* reply = nullptr;
    const std::string utf8Url = url.toStdString();
    int r = sd_bus_call_method (bus,
                                kCtrlBusName,
                                kCtrlPath,
                                kCtrlIface,
                                "ActivateInstance",
                                &err,
                                &reply,
                                "s",
                                utf8Url.c_str());

    sd_bus_error_free (&err);
    sd_bus_message_unref (reply);
    sd_bus_unref (bus);
    return r >= 0;
}

LinuxSystemTray::LinuxSystemTray() = default;

LinuxSystemTray::~LinuxSystemTray()
{
    stop();
}

void LinuxSystemTray::buildIconPixmaps()
{
    iconConnectedBytes = renderTrayIconArgb32 (kIconSize, Colour (0xff22c55e));
    iconDisconnectedBytes = renderTrayIconArgb32 (kIconSize, Colour (0xfff59e0b));
}

bool LinuxSystemTray::start (Callbacks cbs, const State& initialState)
{
    if (running.load (std::memory_order_acquire))
        return true;

    callbacks = std::move (cbs);
    {
        std::lock_guard<std::mutex> lock (stateMutex);
        state = initialState;
        menuRevision = 1;
    }

    buildIconPixmaps();

    // Probe session bus + StatusNotifierWatcher availability synchronously so the
    // caller knows immediately whether start-hidden / close-to-tray is safe.
    sd_bus* probeBus = nullptr;
    if (sd_bus_open_user (&probeBus) < 0 || probeBus == nullptr)
    {
        trayAvailable.store (false, std::memory_order_release);
        return false;
    }

    const bool hasWatcher = busNameHasOwner (probeBus, kWatcherNameKde)
                         || busNameHasOwner (probeBus, kWatcherNameFdo);
    trayAvailable.store (hasWatcher, std::memory_order_release);
    sd_bus_unref (probeBus);

    wakeupFd = eventfd (0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (wakeupFd < 0)
        return false;

    stopping.store (false, std::memory_order_release);
    running.store (true, std::memory_order_release);
    workerThread = std::thread ([this]() { workerMain(); });
    return true;
}

void LinuxSystemTray::stop()
{
    if (! running.exchange (false, std::memory_order_acq_rel))
        return;

    stopping.store (true, std::memory_order_release);
    signalWorker (0);

    if (workerThread.joinable())
        workerThread.join();

    if (wakeupFd >= 0)
    {
        ::close (wakeupFd);
        wakeupFd = -1;
    }

    trayAvailable.store (false, std::memory_order_release);
}

void LinuxSystemTray::updateState (const State& newState)
{
    uint32_t flags = 0;
    {
        std::lock_guard<std::mutex> lock (stateMutex);
        if (state == newState)
            return;

        if (state.connected != newState.connected)
            flags |= kSignalIcon | kSignalTitle | kSignalMenu;
        else if (state.groupName != newState.groupName
                 || state.peerCount != newState.peerCount
                 || state.useChinese != newState.useChinese)
            flags |= kSignalTitle | kSignalMenu;
        else if (state.windowVisible != newState.windowVisible)
            flags |= kSignalMenu;

        state = newState;
        if ((flags & kSignalMenu) != 0)
            ++menuRevision;
    }

    if (flags != 0)
        signalWorker (flags);
}

void LinuxSystemTray::signalWorker (uint32_t flags)
{
    if (flags != 0)
        pendingSignals.fetch_or (flags, std::memory_order_acq_rel);

    if (wakeupFd >= 0)
    {
        const uint64_t one = 1;
        ssize_t ignored = ::write (wakeupFd, &one, sizeof (one));
        (void) ignored;
    }
}

LinuxSystemTray::State LinuxSystemTray::snapshotState() const
{
    std::lock_guard<std::mutex> lock (stateMutex);
    return state;
}

std::string LinuxSystemTray::buildTitle (const State& st) const
{
    if (st.connected)
    {
        if (st.useChinese)
            return st.groupName.empty() ? "SonoBus - 已连接" : ("SonoBus - 已连接: " + st.groupName);
        return st.groupName.empty() ? "SonoBus - Connected" : ("SonoBus - Connected: " + st.groupName);
    }

    return st.useChinese ? "SonoBus - 未连接" : "SonoBus - Disconnected";
}

std::string LinuxSystemTray::buildStatusLabel (const State& st) const
{
    if (st.connected)
    {
        if (st.useChinese)
        {
            if (st.groupName.empty())
                return "状态: 已连接";
            return "已连接: " + st.groupName + " (" + std::to_string (st.peerCount) + " 位成员)";
        }
        if (st.groupName.empty())
            return "Status: Connected";
        return "Connected: " + st.groupName + " (" + std::to_string (st.peerCount) + " peers)";
    }

    return st.useChinese ? "状态: 未连接群组" : "Status: Not connected";
}

std::string LinuxSystemTray::buildTooltipBody (const State& st) const
{
    std::string body = buildStatusLabel (st);
    if (st.useChinese)
        body += "\n左键打开或隐藏窗口，右键打开菜单";
    else
        body += "\nLeft-click to toggle window, right-click for menu";
    return body;
}

void LinuxSystemTray::dispatchCallback (std::function<void()> fn)
{
    if (! fn || stopping.load (std::memory_order_acquire))
        return;

    MessageManager::callAsync ([fn = std::move (fn)]() mutable
    {
        fn();
    });
}

void LinuxSystemTray::registerWithWatcher (sd_bus* bus)
{
    if (bus == nullptr)
        return;

    bool registered = false;
    const char* watchers[] = { kWatcherNameKde, kWatcherNameFdo };
    for (const char* watcher : watchers)
    {
        if (! busNameHasOwner (bus, watcher))
            continue;

        sd_bus_error err = SD_BUS_ERROR_NULL;
        sd_bus_message* reply = nullptr;
        int r = sd_bus_call_method (bus,
                                    watcher,
                                    kWatcherPath,
                                    watcher,
                                    "RegisterStatusNotifierItem",
                                    &err,
                                    &reply,
                                    "s",
                                    kSniPath);
        sd_bus_error_free (&err);
        sd_bus_message_unref (reply);
        if (r >= 0)
        {
            registered = true;
            break;
        }
    }

    trayAvailable.store (registered, std::memory_order_release);
}

//==============================================================================
// StatusNotifierItem vtable handlers
//==============================================================================
int LinuxSystemTray::sniGetCategory (sd_bus*, const char*, const char*, const char*, sd_bus_message* reply, void*, sd_bus_error*)
{
    return sd_bus_message_append (reply, "s", "ApplicationStatus");
}

int LinuxSystemTray::sniGetId (sd_bus*, const char*, const char*, const char*, sd_bus_message* reply, void*, sd_bus_error*)
{
    return sd_bus_message_append (reply, "s", "sonobus");
}

int LinuxSystemTray::sniGetTitle (sd_bus*, const char*, const char*, const char*, sd_bus_message* reply, void* userdata, sd_bus_error*)
{
    auto* self = static_cast<LinuxSystemTray*> (userdata);
    const std::string title = self->buildTitle (self->snapshotState());
    return sd_bus_message_append (reply, "s", title.c_str());
}

int LinuxSystemTray::sniGetStatus (sd_bus*, const char*, const char*, const char*, sd_bus_message* reply, void*, sd_bus_error*)
{
    return sd_bus_message_append (reply, "s", "Active");
}

int LinuxSystemTray::sniGetWindowId (sd_bus*, const char*, const char*, const char*, sd_bus_message* reply, void*, sd_bus_error*)
{
    return sd_bus_message_append (reply, "i", static_cast<int32_t> (0));
}

int LinuxSystemTray::sniGetEmptyString (sd_bus*, const char*, const char*, const char*, sd_bus_message* reply, void*, sd_bus_error*)
{
    return sd_bus_message_append (reply, "s", "");
}

int LinuxSystemTray::sniGetEmptyPixmap (sd_bus*, const char*, const char*, const char*, sd_bus_message* reply, void*, sd_bus_error*)
{
    int r = sd_bus_message_open_container (reply, 'a', "(iiay)");
    if (r < 0) return r;
    return sd_bus_message_close_container (reply);
}

int LinuxSystemTray::sniGetIconPixmap (sd_bus*, const char*, const char*, const char*, sd_bus_message* reply, void* userdata, sd_bus_error*)
{
    auto* self = static_cast<LinuxSystemTray*> (userdata);
    const State st = self->snapshotState();
    const auto& bytes = st.connected ? self->iconConnectedBytes : self->iconDisconnectedBytes;

    int r = sd_bus_message_open_container (reply, 'a', "(iiay)");
    if (r < 0) return r;
    r = sd_bus_message_open_container (reply, 'r', "iiay");
    if (r < 0) return r;
    r = sd_bus_message_append (reply, "ii", static_cast<int32_t> (kIconSize), static_cast<int32_t> (kIconSize));
    if (r < 0) return r;
    r = sd_bus_message_append_array (reply, 'y', bytes.data(), bytes.size());
    if (r < 0) return r;
    r = sd_bus_message_close_container (reply);
    if (r < 0) return r;
    return sd_bus_message_close_container (reply);
}

int LinuxSystemTray::sniGetItemIsMenu (sd_bus*, const char*, const char*, const char*, sd_bus_message* reply, void*, sd_bus_error*)
{
    return sd_bus_message_append (reply, "b", 0);
}

int LinuxSystemTray::sniGetMenuPath (sd_bus*, const char*, const char*, const char*, sd_bus_message* reply, void*, sd_bus_error*)
{
    return sd_bus_message_append (reply, "o", kMenuPath);
}

int LinuxSystemTray::sniGetToolTip (sd_bus*, const char*, const char*, const char*, sd_bus_message* reply, void* userdata, sd_bus_error*)
{
    auto* self = static_cast<LinuxSystemTray*> (userdata);
    const std::string body = self->buildTooltipBody (self->snapshotState());

    int r = sd_bus_message_open_container (reply, 'r', "sa(iiay)ss");
    if (r < 0) return r;
    r = sd_bus_message_append (reply, "s", "");
    if (r < 0) return r;
    r = sd_bus_message_open_container (reply, 'a', "(iiay)");
    if (r < 0) return r;
    r = sd_bus_message_close_container (reply);
    if (r < 0) return r;
    r = sd_bus_message_append (reply, "ss", "SonoBus", body.c_str());
    if (r < 0) return r;
    return sd_bus_message_close_container (reply);
}

int LinuxSystemTray::sniActivate (sd_bus_message* m, void* userdata, sd_bus_error*)
{
    auto* self = static_cast<LinuxSystemTray*> (userdata);
    self->dispatchCallback (self->callbacks.onToggleWindow);
    return sd_bus_reply_method_return (m, "");
}

int LinuxSystemTray::sniNoOp (sd_bus_message* m, void*, sd_bus_error*)
{
    return sd_bus_reply_method_return (m, "");
}

//==============================================================================
// com.canonical.dbusmenu vtable handlers
//==============================================================================
int LinuxSystemTray::menuGetVersion (sd_bus*, const char*, const char*, const char*, sd_bus_message* reply, void*, sd_bus_error*)
{
    return sd_bus_message_append (reply, "u", static_cast<uint32_t> (4));
}

int LinuxSystemTray::menuGetTextDirection (sd_bus*, const char*, const char*, const char*, sd_bus_message* reply, void*, sd_bus_error*)
{
    return sd_bus_message_append (reply, "s", "ltr");
}

int LinuxSystemTray::menuGetStatus (sd_bus*, const char*, const char*, const char*, sd_bus_message* reply, void*, sd_bus_error*)
{
    return sd_bus_message_append (reply, "s", "normal");
}

int LinuxSystemTray::menuGetIconThemePath (sd_bus*, const char*, const char*, const char*, sd_bus_message* reply, void*, sd_bus_error*)
{
    int r = sd_bus_message_open_container (reply, 'a', "s");
    if (r < 0) return r;
    return sd_bus_message_close_container (reply);
}

int LinuxSystemTray::appendMenuItem (sd_bus_message* reply, int32_t id, const State& st, bool includeChildren) const
{
    int r = sd_bus_message_open_container (reply, 'r', "ia{sv}av");
    if (r < 0) return r;

    r = sd_bus_message_append (reply, "i", id);
    if (r < 0) return r;

    r = sd_bus_message_open_container (reply, 'a', "{sv}");
    if (r < 0) return r;

    switch (id)
    {
        case kMenuRoot:
            r = appendStringDictEntry (reply, "children-display", "submenu");
            break;

        case kMenuStatus:
        {
            const std::string statusLabel = buildStatusLabel (st);
            r = appendStringDictEntry (reply, "label", statusLabel.c_str());
            if (r >= 0) r = appendBoolDictEntry (reply, "enabled", false);
            if (r >= 0) r = appendBoolDictEntry (reply, "visible", true);
            break;
        }

        case kMenuSepTop:
        case kMenuSepBottom:
            r = appendStringDictEntry (reply, "type", "separator");
            if (r >= 0) r = appendBoolDictEntry (reply, "visible", true);
            break;

        case kMenuToggleWindow:
        {
            const char* label = st.windowVisible
                ? (st.useChinese ? "隐藏窗口" : "Hide Window")
                : (st.useChinese ? "打开窗口" : "Show Window");
            r = appendStringDictEntry (reply, "label", label);
            if (r >= 0) r = appendBoolDictEntry (reply, "enabled", true);
            if (r >= 0) r = appendBoolDictEntry (reply, "visible", true);
            break;
        }

        case kMenuReconnect:
        {
            const char* label = st.useChinese ? "重新连接上次群组" : "Reconnect Last Group";
            r = appendStringDictEntry (reply, "label", label);
            if (r >= 0) r = appendBoolDictEntry (reply, "enabled", true);
            if (r >= 0) r = appendBoolDictEntry (reply, "visible", true);
            break;
        }

        case kMenuDisconnect:
        {
            const char* label = st.useChinese ? "断开当前连接" : "Disconnect";
            r = appendStringDictEntry (reply, "label", label);
            if (r >= 0) r = appendBoolDictEntry (reply, "enabled", st.connected);
            if (r >= 0) r = appendBoolDictEntry (reply, "visible", true);
            break;
        }

        case kMenuQuit:
        {
            const char* label = st.useChinese ? "退出 SonoBus" : "Quit SonoBus";
            r = appendStringDictEntry (reply, "label", label);
            if (r >= 0) r = appendBoolDictEntry (reply, "enabled", true);
            if (r >= 0) r = appendBoolDictEntry (reply, "visible", true);
            if (r >= 0) r = appendStringDictEntry (reply, "disposition", "warning");
            break;
        }

        default:
            break;
    }

    if (r < 0) return r;
    r = sd_bus_message_close_container (reply); // a{sv}
    if (r < 0) return r;

    r = sd_bus_message_open_container (reply, 'a', "v");
    if (r < 0) return r;

    if (id == kMenuRoot && includeChildren)
    {
        const int32_t children[] = {
            kMenuStatus,
            kMenuSepTop,
            kMenuToggleWindow,
            kMenuReconnect,
            kMenuDisconnect,
            kMenuSepBottom,
            kMenuQuit
        };
        for (int32_t childId : children)
        {
            r = sd_bus_message_open_container (reply, 'v', "(ia{sv}av)");
            if (r < 0) return r;
            r = appendMenuItem (reply, childId, st, false);
            if (r < 0) return r;
            r = sd_bus_message_close_container (reply);
            if (r < 0) return r;
        }
    }

    r = sd_bus_message_close_container (reply); // av
    if (r < 0) return r;
    return sd_bus_message_close_container (reply); // (ia{sv}av)
}

int LinuxSystemTray::menuGetLayout (sd_bus_message* m, void* userdata, sd_bus_error*)
{
    auto* self = static_cast<LinuxSystemTray*> (userdata);
    int32_t parentId = 0;
    int32_t recursionDepth = -1;

    int r = sd_bus_message_read (m, "ii", &parentId, &recursionDepth);
    if (r < 0) return r;
    r = sd_bus_message_skip (m, "as");
    if (r < 0) return r;

    State st;
    uint32_t rev = 1;
    {
        std::lock_guard<std::mutex> lock (self->stateMutex);
        st = self->state;
        rev = self->menuRevision;
    }

    sd_bus_message* reply = nullptr;
    r = sd_bus_message_new_method_return (m, &reply);
    if (r < 0) return r;

    r = sd_bus_message_append (reply, "u", rev);
    if (r >= 0)
        r = self->appendMenuItem (reply, parentId, st, recursionDepth != 0);

    if (r >= 0)
        r = sd_bus_send (sd_bus_message_get_bus (m), reply, nullptr);

    sd_bus_message_unref (reply);
    return r;
}

int LinuxSystemTray::menuGetGroupProperties (sd_bus_message* m, void*, sd_bus_error*)
{
    sd_bus_message* reply = nullptr;
    int r = sd_bus_message_new_method_return (m, &reply);
    if (r < 0) return r;
    r = sd_bus_message_open_container (reply, 'a', "(ia{sv})");
    if (r >= 0) r = sd_bus_message_close_container (reply);
    if (r >= 0) r = sd_bus_send (sd_bus_message_get_bus (m), reply, nullptr);
    sd_bus_message_unref (reply);
    return r;
}

int LinuxSystemTray::menuGetProperty (sd_bus_message* m, void*, sd_bus_error*)
{
    sd_bus_message* reply = nullptr;
    int r = sd_bus_message_new_method_return (m, &reply);
    if (r < 0) return r;
    r = sd_bus_message_append (reply, "v", "s", "");
    if (r >= 0) r = sd_bus_send (sd_bus_message_get_bus (m), reply, nullptr);
    sd_bus_message_unref (reply);
    return r;
}

int LinuxSystemTray::menuEvent (sd_bus_message* m, void* userdata, sd_bus_error*)
{
    auto* self = static_cast<LinuxSystemTray*> (userdata);
    int32_t id = 0;
    const char* eventId = nullptr;

    int r = sd_bus_message_read (m, "is", &id, &eventId);
    if (r < 0) return r;
    r = sd_bus_message_skip (m, "vu");
    if (r < 0) return r;

    if (eventId != nullptr && std::strcmp (eventId, "clicked") == 0)
    {
        switch (id)
        {
            case kMenuToggleWindow:
                self->dispatchCallback (self->callbacks.onToggleWindow);
                break;
            case kMenuReconnect:
                self->dispatchCallback (self->callbacks.onReconnect);
                break;
            case kMenuDisconnect:
                self->dispatchCallback (self->callbacks.onDisconnect);
                break;
            case kMenuQuit:
                self->dispatchCallback (self->callbacks.onQuit);
                break;
            default:
                break;
        }
    }

    return sd_bus_reply_method_return (m, "");
}

int LinuxSystemTray::menuEventGroup (sd_bus_message* m, void*, sd_bus_error*)
{
    sd_bus_message* reply = nullptr;
    int r = sd_bus_message_new_method_return (m, &reply);
    if (r < 0) return r;
    r = sd_bus_message_open_container (reply, 'a', "i");
    if (r >= 0) r = sd_bus_message_close_container (reply);
    if (r >= 0) r = sd_bus_send (sd_bus_message_get_bus (m), reply, nullptr);
    sd_bus_message_unref (reply);
    return r;
}

int LinuxSystemTray::menuAboutToShow (sd_bus_message* m, void*, sd_bus_error*)
{
    return sd_bus_reply_method_return (m, "b", 0);
}

int LinuxSystemTray::menuAboutToShowGroup (sd_bus_message* m, void*, sd_bus_error*)
{
    sd_bus_message* reply = nullptr;
    int r = sd_bus_message_new_method_return (m, &reply);
    if (r < 0) return r;
    r = sd_bus_message_open_container (reply, 'a', "i");
    if (r >= 0) r = sd_bus_message_close_container (reply);
    if (r >= 0) r = sd_bus_message_open_container (reply, 'a', "i");
    if (r >= 0) r = sd_bus_message_close_container (reply);
    if (r >= 0) r = sd_bus_send (sd_bus_message_get_bus (m), reply, nullptr);
    sd_bus_message_unref (reply);
    return r;
}

//==============================================================================
// net.sonobus.TrayControl vtable handlers
//==============================================================================
int LinuxSystemTray::ctrlActivateInstance (sd_bus_message* m, void* userdata, sd_bus_error*)
{
    auto* self = static_cast<LinuxSystemTray*> (userdata);
    const char* url = nullptr;
    int r = sd_bus_message_read (m, "s", &url);
    if (r < 0) return r;

    const String urlStr (url != nullptr ? String::fromUTF8 (url) : String());
    if (urlStr.isNotEmpty() && self->callbacks.onOpenUrl)
    {
        auto fn = self->callbacks.onOpenUrl;
        self->dispatchCallback ([fn = std::move (fn), urlStr]() { fn (urlStr); });
    }
    else
    {
        self->dispatchCallback (self->callbacks.onShowWindow);
    }

    return sd_bus_reply_method_return (m, "");
}

int LinuxSystemTray::ctrlShowWindow (sd_bus_message* m, void* userdata, sd_bus_error*)
{
    auto* self = static_cast<LinuxSystemTray*> (userdata);
    self->dispatchCallback (self->callbacks.onShowWindow);
    return sd_bus_reply_method_return (m, "");
}

int LinuxSystemTray::ctrlHideWindow (sd_bus_message* m, void* userdata, sd_bus_error*)
{
    auto* self = static_cast<LinuxSystemTray*> (userdata);
    self->dispatchCallback (self->callbacks.onHideWindow);
    return sd_bus_reply_method_return (m, "");
}

int LinuxSystemTray::ctrlToggleWindow (sd_bus_message* m, void* userdata, sd_bus_error*)
{
    auto* self = static_cast<LinuxSystemTray*> (userdata);
    self->dispatchCallback (self->callbacks.onToggleWindow);
    return sd_bus_reply_method_return (m, "");
}

int LinuxSystemTray::ctrlReconnect (sd_bus_message* m, void* userdata, sd_bus_error*)
{
    auto* self = static_cast<LinuxSystemTray*> (userdata);
    self->dispatchCallback (self->callbacks.onReconnect);
    return sd_bus_reply_method_return (m, "");
}

int LinuxSystemTray::ctrlDisconnect (sd_bus_message* m, void* userdata, sd_bus_error*)
{
    auto* self = static_cast<LinuxSystemTray*> (userdata);
    self->dispatchCallback (self->callbacks.onDisconnect);
    return sd_bus_reply_method_return (m, "");
}

int LinuxSystemTray::ctrlQuit (sd_bus_message* m, void* userdata, sd_bus_error*)
{
    auto* self = static_cast<LinuxSystemTray*> (userdata);
    self->dispatchCallback (self->callbacks.onQuit);
    return sd_bus_reply_method_return (m, "");
}

int LinuxSystemTray::ctrlGetStatus (sd_bus_message* m, void* userdata, sd_bus_error*)
{
    auto* self = static_cast<LinuxSystemTray*> (userdata);
    const State st = self->snapshotState();
    return sd_bus_reply_method_return (m,
                                       "bsib",
                                       st.connected ? 1 : 0,
                                       st.groupName.c_str(),
                                       static_cast<int32_t> (st.peerCount),
                                       st.windowVisible ? 1 : 0);
}

int LinuxSystemTray::onWatcherOwnerChanged (sd_bus_message* m, void* userdata, sd_bus_error*)
{
    auto* self = static_cast<LinuxSystemTray*> (userdata);
    const char* name = nullptr;
    const char* oldOwner = nullptr;
    const char* newOwner = nullptr;

    if (sd_bus_message_read (m, "sss", &name, &oldOwner, &newOwner) < 0 || name == nullptr)
        return 0;

    if (std::strcmp (name, kWatcherNameKde) == 0 || std::strcmp (name, kWatcherNameFdo) == 0)
    {
        if (newOwner != nullptr && newOwner[0] != '\0')
            self->signalWorker (kSignalRereg);
        else
            self->trayAvailable.store (false, std::memory_order_release);
    }

    return 0;
}

//==============================================================================
// D-Bus vtables and worker loop
//==============================================================================
void LinuxSystemTray::workerMain()
{
    static const sd_bus_vtable kSniVtable[] = {
        SD_BUS_VTABLE_START (0),
        SD_BUS_PROPERTY ("Category", "s", LinuxSystemTray::sniGetCategory, 0, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_PROPERTY ("Id", "s", LinuxSystemTray::sniGetId, 0, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_PROPERTY ("Title", "s", LinuxSystemTray::sniGetTitle, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        SD_BUS_PROPERTY ("Status", "s", LinuxSystemTray::sniGetStatus, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        SD_BUS_PROPERTY ("WindowId", "i", LinuxSystemTray::sniGetWindowId, 0, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_PROPERTY ("IconName", "s", LinuxSystemTray::sniGetEmptyString, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        SD_BUS_PROPERTY ("IconPixmap", "a(iiay)", LinuxSystemTray::sniGetIconPixmap, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        SD_BUS_PROPERTY ("AttentionIconName", "s", LinuxSystemTray::sniGetEmptyString, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        SD_BUS_PROPERTY ("AttentionIconPixmap", "a(iiay)", LinuxSystemTray::sniGetEmptyPixmap, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        SD_BUS_PROPERTY ("AttentionMovieName", "s", LinuxSystemTray::sniGetEmptyString, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        SD_BUS_PROPERTY ("OverlayIconName", "s", LinuxSystemTray::sniGetEmptyString, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        SD_BUS_PROPERTY ("OverlayIconPixmap", "a(iiay)", LinuxSystemTray::sniGetEmptyPixmap, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        SD_BUS_PROPERTY ("IconThemePath", "s", LinuxSystemTray::sniGetEmptyString, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        SD_BUS_PROPERTY ("ItemIsMenu", "b", LinuxSystemTray::sniGetItemIsMenu, 0, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_PROPERTY ("Menu", "o", LinuxSystemTray::sniGetMenuPath, 0, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_PROPERTY ("ToolTip", "(sa(iiay)ss)", LinuxSystemTray::sniGetToolTip, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        SD_BUS_METHOD ("Activate", "ii", "", LinuxSystemTray::sniActivate, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD ("SecondaryActivate", "ii", "", LinuxSystemTray::sniActivate, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD ("ContextMenu", "ii", "", LinuxSystemTray::sniNoOp, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD ("Scroll", "is", "", LinuxSystemTray::sniNoOp, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD ("ProvideXdgActivationToken", "s", "", LinuxSystemTray::sniNoOp, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_SIGNAL ("NewTitle", "", 0),
        SD_BUS_SIGNAL ("NewIcon", "", 0),
        SD_BUS_SIGNAL ("NewAttentionIcon", "", 0),
        SD_BUS_SIGNAL ("NewOverlayIcon", "", 0),
        SD_BUS_SIGNAL ("NewStatus", "s", 0),
        SD_BUS_SIGNAL ("NewToolTip", "", 0),
        SD_BUS_VTABLE_END
    };

    static const sd_bus_vtable kMenuVtable[] = {
        SD_BUS_VTABLE_START (0),
        SD_BUS_PROPERTY ("Version", "u", LinuxSystemTray::menuGetVersion, 0, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_PROPERTY ("TextDirection", "s", LinuxSystemTray::menuGetTextDirection, 0, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_PROPERTY ("Status", "s", LinuxSystemTray::menuGetStatus, 0, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_PROPERTY ("IconThemePath", "as", LinuxSystemTray::menuGetIconThemePath, 0, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_METHOD ("GetLayout", "iias", "u(ia{sv}av)", LinuxSystemTray::menuGetLayout, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD ("GetGroupProperties", "aias", "a(ia{sv})", LinuxSystemTray::menuGetGroupProperties, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD ("GetProperty", "is", "v", LinuxSystemTray::menuGetProperty, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD ("Event", "isvu", "", LinuxSystemTray::menuEvent, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD ("EventGroup", "a(isvu)", "ai", LinuxSystemTray::menuEventGroup, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD ("AboutToShow", "i", "b", LinuxSystemTray::menuAboutToShow, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD ("AboutToShowGroup", "ai", "aiai", LinuxSystemTray::menuAboutToShowGroup, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_SIGNAL ("ItemsPropertiesUpdated", "a(ia{sv})a(ias)", 0),
        SD_BUS_SIGNAL ("LayoutUpdated", "ui", 0),
        SD_BUS_SIGNAL ("ItemActivationRequested", "iu", 0),
        SD_BUS_VTABLE_END
    };

    static const sd_bus_vtable kCtrlVtable[] = {
        SD_BUS_VTABLE_START (0),
        SD_BUS_METHOD ("ActivateInstance", "s", "", LinuxSystemTray::ctrlActivateInstance, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD ("ShowWindow", "", "", LinuxSystemTray::ctrlShowWindow, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD ("HideWindow", "", "", LinuxSystemTray::ctrlHideWindow, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD ("ToggleWindow", "", "", LinuxSystemTray::ctrlToggleWindow, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD ("Reconnect", "", "", LinuxSystemTray::ctrlReconnect, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD ("Disconnect", "", "", LinuxSystemTray::ctrlDisconnect, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD ("Quit", "", "", LinuxSystemTray::ctrlQuit, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD ("GetStatus", "", "bsib", LinuxSystemTray::ctrlGetStatus, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_VTABLE_END
    };

    sd_bus* bus = nullptr;
    if (sd_bus_open_user (&bus) < 0 || bus == nullptr)
    {
        trayAvailable.store (false, std::memory_order_release);
        return;
    }

    sd_bus_slot* sniKdeSlot = nullptr;
    sd_bus_slot* sniFdoSlot = nullptr;
    sd_bus_slot* menuSlot = nullptr;
    sd_bus_slot* ctrlSlot = nullptr;
    sd_bus_slot* ownerWatchSlot = nullptr;

    sd_bus_add_object_vtable (bus, &sniKdeSlot, kSniPath, kSniIfaceKde, kSniVtable, this);
    sd_bus_add_object_vtable (bus, &sniFdoSlot, kSniPath, kSniIfaceFdo, kSniVtable, this);
    sd_bus_add_object_vtable (bus, &menuSlot, kMenuPath, kMenuIface, kMenuVtable, this);
    sd_bus_add_object_vtable (bus, &ctrlSlot, kCtrlPath, kCtrlIface, kCtrlVtable, this);

    sd_bus_request_name (bus, kCtrlBusName, 0);

    sd_bus_match_signal (bus,
                         &ownerWatchSlot,
                         "org.freedesktop.DBus",
                         "/org/freedesktop/DBus",
                         "org.freedesktop.DBus",
                         "NameOwnerChanged",
                         &LinuxSystemTray::onWatcherOwnerChanged,
                         this);

    registerWithWatcher (bus);

    while (! stopping.load (std::memory_order_acquire))
    {
        for (;;)
        {
            int r = sd_bus_process (bus, nullptr);
            if (r <= 0)
                break;
        }

        const uint32_t flags = pendingSignals.exchange (0, std::memory_order_acq_rel);
        if (flags != 0)
        {
            if ((flags & kSignalRereg) != 0)
                registerWithWatcher (bus);

            if ((flags & kSignalIcon) != 0)
            {
                sd_bus_emit_signal (bus, kSniPath, kSniIfaceKde, "NewIcon", "");
                sd_bus_emit_signal (bus, kSniPath, kSniIfaceFdo, "NewIcon", "");
            }
            if ((flags & kSignalTitle) != 0)
            {
                sd_bus_emit_signal (bus, kSniPath, kSniIfaceKde, "NewTitle", "");
                sd_bus_emit_signal (bus, kSniPath, kSniIfaceFdo, "NewTitle", "");
                sd_bus_emit_signal (bus, kSniPath, kSniIfaceKde, "NewToolTip", "");
                sd_bus_emit_signal (bus, kSniPath, kSniIfaceFdo, "NewToolTip", "");
            }
            if ((flags & kSignalMenu) != 0)
            {
                uint32_t rev = 1;
                {
                    std::lock_guard<std::mutex> lock (stateMutex);
                    rev = menuRevision;
                }
                sd_bus_emit_signal (bus, kMenuPath, kMenuIface, "LayoutUpdated", "ui", rev, static_cast<int32_t> (kMenuRoot));
            }
            sd_bus_flush (bus);
        }

        if (stopping.load (std::memory_order_acquire))
            break;

        const int busFd = sd_bus_get_fd (bus);
        const int busEvents = sd_bus_get_events (bus);
        uint64_t busTimeoutUsec = UINT64_MAX;
        sd_bus_get_timeout (bus, &busTimeoutUsec);

        int timeoutMs = -1;
        if (busTimeoutUsec != UINT64_MAX)
        {
            struct timespec ts {};
            clock_gettime (CLOCK_MONOTONIC, &ts);
            const uint64_t monoUsec = static_cast<uint64_t> (ts.tv_sec) * 1000000ull
                                    + static_cast<uint64_t> (ts.tv_nsec) / 1000ull;
            if (busTimeoutUsec <= monoUsec)
                timeoutMs = 0;
            else
                timeoutMs = static_cast<int> (std::min<uint64_t> ((busTimeoutUsec - monoUsec + 999ull) / 1000ull, 60000ull));
        }

        struct pollfd fds[2] {};
        fds[0].fd = busFd;
        fds[0].events = static_cast<short> (busEvents);
        fds[1].fd = wakeupFd;
        fds[1].events = POLLIN;

        int pr = ::poll (fds, 2, timeoutMs);
        if (pr > 0 && (fds[1].revents & POLLIN) != 0)
        {
            uint64_t drained = 0;
            ssize_t ignored = ::read (wakeupFd, &drained, sizeof (drained));
            (void) ignored;
        }
    }

    sd_bus_release_name (bus, kCtrlBusName);
    sd_bus_slot_unref (ownerWatchSlot);
    sd_bus_slot_unref (ctrlSlot);
    sd_bus_slot_unref (menuSlot);
    sd_bus_slot_unref (sniFdoSlot);
    sd_bus_slot_unref (sniKdeSlot);
    sd_bus_flush_close_unref (bus);
}

} // namespace juce

#endif // JUCE_LINUX && SONOBUS_USE_LINUX_TRAY
