// SPDX-License-Identifier: GPLv3-or-later WITH Appstore-exception
#pragma once

#include <JuceHeader.h>

#if JUCE_LINUX && defined (SONOBUS_USE_LINUX_TRAY)

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

struct sd_bus;
struct sd_bus_error;
struct sd_bus_message;
struct sd_bus_slot;

namespace juce
{

/**
 * Native Linux StatusNotifierItem + com.canonical.dbusmenu system tray icon
 * and single-instance D-Bus control service backed by libsystemd (sd-bus).
 *
 * All sd-bus operations run on a dedicated worker thread; UI callbacks are
 * marshalled back to the JUCE MessageManager thread via callAsync.
 */
class LinuxSystemTray
{
public:
    struct State
    {
        bool connected = false;
        std::string groupName;
        int peerCount = 0;
        bool windowVisible = false;
        bool useChinese = false;

        bool operator== (const State& other) const noexcept
        {
            return connected == other.connected
                && groupName == other.groupName
                && peerCount == other.peerCount
                && windowVisible == other.windowVisible
                && useChinese == other.useChinese;
        }

        bool operator!= (const State& other) const noexcept { return ! (*this == other); }
    };

    struct Callbacks
    {
        std::function<void()> onShowWindow;
        std::function<void()> onHideWindow;
        std::function<void()> onToggleWindow;
        std::function<void()> onReconnect;
        std::function<void()> onDisconnect;
        std::function<void()> onQuit;
        std::function<void(const String&)> onOpenUrl;
    };

    /**
     * Checks if another SonoBus standalone instance already owns
     * net.sonobus.TrayControl on the session bus and asks it to show its window
     * (and optionally handle a sonobus:// URL).
     */
    static bool activateExistingInstance (const String& url = {});

    LinuxSystemTray();
    ~LinuxSystemTray();

    /**
     * Starts the D-Bus worker thread, exports StatusNotifierItem + DBusMenu +
     * TrayControl, and registers with StatusNotifierWatcher when available.
     *
     * Returns true if the session D-Bus connection succeeded. Check
     * isTrayAvailable() to see whether a StatusNotifierWatcher host is active.
     */
    bool start (Callbacks callbacks, const State& initialState);
    void stop();

    bool isTrayAvailable() const noexcept { return trayAvailable.load (std::memory_order_acquire); }

    void updateState (const State& newState);

private:
    static constexpr int kIconSize = 48;

    static constexpr int32_t kMenuRoot = 0;
    static constexpr int32_t kMenuStatus = 1;
    static constexpr int32_t kMenuSepTop = 2;
    static constexpr int32_t kMenuToggleWindow = 3;
    static constexpr int32_t kMenuReconnect = 4;
    static constexpr int32_t kMenuDisconnect = 5;
    static constexpr int32_t kMenuSepBottom = 6;
    static constexpr int32_t kMenuQuit = 7;

    enum PendingSignals : uint32_t
    {
        kSignalIcon   = 1u << 0,
        kSignalTitle  = 1u << 1,
        kSignalMenu   = 1u << 2,
        kSignalRereg  = 1u << 3,
    };

    void buildIconPixmaps();
    void signalWorker (uint32_t flags);
    void workerMain();
    void registerWithWatcher (sd_bus* bus);
    void dispatchCallback (std::function<void()> fn);

    State snapshotState() const;
    std::string buildTitle (const State& st) const;
    std::string buildStatusLabel (const State& st) const;
    std::string buildTooltipBody (const State& st) const;
    int appendMenuItem (sd_bus_message* reply, int32_t id, const State& st, bool includeChildren) const;

    // sd-bus vtable handlers (called exclusively on worker thread)
    static int sniGetCategory (sd_bus*, const char*, const char*, const char*, sd_bus_message*, void*, sd_bus_error*);
    static int sniGetId (sd_bus*, const char*, const char*, const char*, sd_bus_message*, void*, sd_bus_error*);
    static int sniGetTitle (sd_bus*, const char*, const char*, const char*, sd_bus_message*, void*, sd_bus_error*);
    static int sniGetStatus (sd_bus*, const char*, const char*, const char*, sd_bus_message*, void*, sd_bus_error*);
    static int sniGetWindowId (sd_bus*, const char*, const char*, const char*, sd_bus_message*, void*, sd_bus_error*);
    static int sniGetEmptyString (sd_bus*, const char*, const char*, const char*, sd_bus_message*, void*, sd_bus_error*);
    static int sniGetEmptyPixmap (sd_bus*, const char*, const char*, const char*, sd_bus_message*, void*, sd_bus_error*);
    static int sniGetIconPixmap (sd_bus*, const char*, const char*, const char*, sd_bus_message*, void*, sd_bus_error*);
    static int sniGetItemIsMenu (sd_bus*, const char*, const char*, const char*, sd_bus_message*, void*, sd_bus_error*);
    static int sniGetMenuPath (sd_bus*, const char*, const char*, const char*, sd_bus_message*, void*, sd_bus_error*);
    static int sniGetToolTip (sd_bus*, const char*, const char*, const char*, sd_bus_message*, void*, sd_bus_error*);
    static int sniActivate (sd_bus_message*, void*, sd_bus_error*);
    static int sniNoOp (sd_bus_message*, void*, sd_bus_error*);

    static int menuGetVersion (sd_bus*, const char*, const char*, const char*, sd_bus_message*, void*, sd_bus_error*);
    static int menuGetTextDirection (sd_bus*, const char*, const char*, const char*, sd_bus_message*, void*, sd_bus_error*);
    static int menuGetStatus (sd_bus*, const char*, const char*, const char*, sd_bus_message*, void*, sd_bus_error*);
    static int menuGetIconThemePath (sd_bus*, const char*, const char*, const char*, sd_bus_message*, void*, sd_bus_error*);
    static int menuGetLayout (sd_bus_message*, void*, sd_bus_error*);
    static int menuGetGroupProperties (sd_bus_message*, void*, sd_bus_error*);
    static int menuGetProperty (sd_bus_message*, void*, sd_bus_error*);
    static int menuEvent (sd_bus_message*, void*, sd_bus_error*);
    static int menuEventGroup (sd_bus_message*, void*, sd_bus_error*);
    static int menuAboutToShow (sd_bus_message*, void*, sd_bus_error*);
    static int menuAboutToShowGroup (sd_bus_message*, void*, sd_bus_error*);

    static int ctrlActivateInstance (sd_bus_message*, void*, sd_bus_error*);
    static int ctrlShowWindow (sd_bus_message*, void*, sd_bus_error*);
    static int ctrlHideWindow (sd_bus_message*, void*, sd_bus_error*);
    static int ctrlToggleWindow (sd_bus_message*, void*, sd_bus_error*);
    static int ctrlReconnect (sd_bus_message*, void*, sd_bus_error*);
    static int ctrlDisconnect (sd_bus_message*, void*, sd_bus_error*);
    static int ctrlQuit (sd_bus_message*, void*, sd_bus_error*);
    static int ctrlGetStatus (sd_bus_message*, void*, sd_bus_error*);

    static int onWatcherOwnerChanged (sd_bus_message*, void*, sd_bus_error*);

    mutable std::mutex stateMutex;
    State state;
    uint32_t menuRevision = 1;
    Callbacks callbacks;

    std::vector<uint8_t> iconConnectedBytes;
    std::vector<uint8_t> iconDisconnectedBytes;

    std::atomic<bool> running { false };
    std::atomic<bool> stopping { false };
    std::atomic<bool> trayAvailable { false };
    std::atomic<uint32_t> pendingSignals { 0 };

    int wakeupFd = -1;
    std::thread workerThread;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (LinuxSystemTray)
};

} // namespace juce

#endif // JUCE_LINUX && SONOBUS_USE_LINUX_TRAY
