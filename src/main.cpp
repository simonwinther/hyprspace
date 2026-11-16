// hyprspace - a Hyprland window overview and Alt+Tab switcher.
//
// Two overlays, one plugin:
//   * hyprspace:overview  - full-screen live overview of all windows/workspaces
//   * hyprspace:switch    - GNOME-style Alt+Tab switcher
//
// The optional window board owns its search field; launching stays native.

#include "globals.hpp"

#include "BuildInfo.hpp"
#include "Config.hpp"
#include "Capture.hpp"
#include "Diagnostics.hpp"
#include "Input.hpp"
#include "Overview.hpp"
#include "OverviewSession.hpp"
#include "WindowBoard.hpp"
#include "HelpOverlay.hpp"
#include "OverlayPolicy.hpp"
#include "CompositorHooks.hpp"
#include "Launch.hpp"
#include <hyprland/src/layout/algorithm/Algorithm.hpp>
#include <hyprland/src/layout/algorithm/TiledAlgorithm.hpp>
#include <hyprland/src/layout/space/Space.hpp>
#include <hyprland/src/layout/supplementary/WorkspaceAlgoMatcher.hpp>
#include "PassElements.hpp"
#include "Switcher.hpp"
#include "Spaces.hpp"
#include "SpaceHooks.hpp"
#include "SpaceSelector.hpp"
#include "InputController.hpp"
#include "Texture.hpp"
#include "Version.hpp"

#include <hyprland/src/Compositor.hpp>
#include <hyprland/src/config/ConfigManager.hpp>
#include <hyprland/src/config/shared/workspace/WorkspaceRuleManager.hpp>
#include <hyprland/src/config/supplementary/propRefresher/PropRefresher.hpp>

extern "C" {
#include <lua.h>
#include <lauxlib.h>
}
#include <hyprland/src/desktop/Workspace.hpp>
#include <hyprland/src/desktop/state/FocusState.hpp>
#include <hyprland/src/desktop/state/LayerState.hpp>
#include <hyprland/src/desktop/view/LayerSurface.hpp>
#include <hyprland/src/devices/IKeyboard.hpp>
#include <hyprland/src/event/EventBus.hpp>
#include <hyprland/src/managers/KeybindManager.hpp>
#include <hyprland/src/managers/SeatManager.hpp>
#include <hyprland/src/managers/SessionLockManager.hpp>
#include <hyprland/src/protocols/InputCapture.hpp>
#include <hyprland/src/desktop/state/ViewState.hpp>
#include <hyprland/src/desktop/view/WLSurface.hpp>
#include <hyprland/src/managers/eventLoop/EventLoopManager.hpp>
#include <hyprland/src/managers/input/InputManager.hpp>
#include <hyprland/src/render/Renderer.hpp>
#include <hyprland/src/state/MonitorState.hpp>
#include <hyprland/protocols/wlr-layer-shell-unstable-v1.hpp>

#include <xkbcommon/xkbcommon.h>

#include <algorithm>
#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <ranges>
#include <unordered_set>
#include <vector>

using namespace hyprspace;

namespace {

    std::unique_ptr<CSwitcher> g_switcher;
    bool                       g_sessionLocked = true;
    UP<SEventLoopDoLaterLock>  g_spaceRebuild;
    UP<SEventLoopDoLaterLock>  g_spaceTopology;
    UP<SEventLoopDoLaterLock>  g_nativeWorkspaceSelection;
    std::vector<PHLMONITORREF> g_spaceOverviewMonitors;
    bool                       g_spaceReopen  = false;
    bool                       g_spacePending = false;

    // Print Screen starts an external layer-shell UI (Omarchy uses a frozen
    // hyprpicker surface plus slurp). While that UI exists, it must sit above
    // hyprspace and receive the input that hyprspace normally owns.
    struct SExternalUiState {
        bool                      pending                = false;
        bool                      active                 = false;
        bool                      deferredSwitcherCommit = false;
        SP<CEventLoopTimer>       timeout;
        UP<SEventLoopDoLaterLock> layerCloseCheck;
    };

    SExternalUiState g_externalUi;

    // Keycodes whose press the overlay swallowed.
    //
    // A key's release must always travel the path its press took, and the
    // decision cannot be re-derived per event: the modifiers, and whether an
    // overlay is still up at all, both change between the two halves of one
    // keystroke. Getting it wrong in either direction breaks something.
    //
    // Pass the press, swallow the release, and the client keeps repeating a key
    // it never saw released. Swallow the press, pass the release — which is what
    // happens to the digit that dismisses the overview, since the overlay has
    // stopped owning input by the time the finger comes up — and Hyprland gets a
    // release for a key it never saw pressed. That desyncs its pressed-key
    // bookkeeping and the *next* keybind silently does not fire, which is why
    // Alt+Tab alternated between working and dead after every overview use.
    std::unordered_set<uint32_t> g_swallowedPresses;
    CButtonCapture               g_mouseButtons;
    bool                         g_panButtonTracked = false;
    std::function<bool()>        g_panConnectionsValid;

    void reconcilePanButton() {
        constexpr uint32_t RMB = 0x111;
        if (!g_panButtonTracked)
            return;
        if (!g_mouseButtons.captured(RMB)) {
            g_panConnectionsValid = {};
            g_panButtonTracked    = false;
            return;
        }
        if (g_panConnectionsValid && !g_panConnectionsValid()) {
            session().cancelPan();
            g_mouseButtons.orphan(RMB);
            g_panConnectionsValid = {};
        }
    }

    std::function<bool()> g_workspaceConnectionsValid;
    bool                  g_workspaceButtonTracked = false;

    void reconcileWorkspaceButton() {
        constexpr uint32_t LMB = 0x110;
        if (!g_workspaceButtonTracked)
            return;
        if (!g_mouseButtons.captured(LMB)) {
            g_workspaceConnectionsValid = {};
            g_workspaceButtonTracked    = false;
            return;
        }
        if (g_workspaceConnectionsValid && !g_workspaceConnectionsValid()) {
            session().cancelWorkspaceDrag();
            g_mouseButtons.orphan(LMB);
            g_workspaceConnectionsValid = {};
        }
    }

    struct SListeners {
        CHyprSignalListener key;
        CHyprSignalListener mouseMove;
        CHyprSignalListener mouseButton;
        CHyprSignalListener mouseAxis;
        CHyprSignalListener renderPreChecks;
        CHyprSignalListener renderPre;
        CHyprSignalListener renderStage;
        CHyprSignalListener monitorRemoved;
        CHyprSignalListener monitorPreAdded;
        CHyprSignalListener monitorAdded;
        CHyprSignalListener workspaceActive;
        CHyprSignalListener configReloaded;
        CHyprSignalListener layerOpened;
        CHyprSignalListener layerClosed;
        CHyprSignalListener sessionLock;
        CHyprSignalListener sessionUnlock;
    };

    SListeners g_listeners;

    // Something is on screen and has to be drawn.
    bool active() {
        return !session().views.empty() || g_switcher;
    }

    // The texture cache is shared by every overlay, so it can only be dropped
    // once the last one is gone. Clearing it from an individual destructor
    // would pull the rendered labels out from under the overviews that are
    // still on screen.
    void releaseIdleResources() {
        if (!active())
            textures().clear();
    }

    // Something on screen still wants the keyboard and pointer.
    //
    // Deliberately narrower than active(). An overlay that has been closed is
    // only an animation playing itself out — it has already committed, and it
    // must not keep swallowing input, or every keystroke in the couple of
    // hundred milliseconds after a close is lost: keybinds included, so the
    // next Alt+Tab or Super+A silently does nothing, and text typed in that
    // window never reaches the app.
    bool overviewLive() {
        return std::ranges::any_of(session().views, [](const auto& o) { return !o->closing(); });
    }

    bool switcherLive() {
        return g_switcher && !g_switcher->closing();
    }

    bool ownsInput() {
        return overlaysAllowed() && (overviewLive() || switcherLive());
    }

    COverview* overviewOn(const PHLMONITOR& monitor) {
        if (!monitor)
            return nullptr;

        for (const auto& o : session().views) {
            if (o->monitor() == monitor)
                return o.get();
        }

        return nullptr;
    }

    COverview* liveOverviewOn(const PHLMONITOR& monitor) {
        auto* o = overviewOn(monitor);
        return o && !o->closing() ? o : nullptr;
    }

    // Keyboard navigation and native commands use the session's selected
    // identity. Pointer motion changes it only when follow_mouse is enabled.
    COverview* keyboardOverview() {
        return session().keyboardView();
    }

    COverview* pointerOverview() {
        const auto pos = g_pInputManager->getMouseCoordsInternal();
        for (const auto& view : session().views)
            if (!view->closing() && view->targetAt(pos))
                return view.get();
        return liveOverviewOn(State::monitorState()->query().vec(pos).run());
    }

    bool foregroundPointer() {
        const auto pos = g_pInputManager->getMouseCoordsInternal();
        return hooks::foregroundPointerAt(pos, session().cursorFollowAvailableAt(pos) || session().cursorConfinementBoundsAt(pos).has_value() ||
                                                   session().zoomCursorTravelAvailableAt(pos));
    }

    bool foregroundKeyboard() {
        if (g_pSeatManager->m_seatGrab || PROTO::inputCapture->isCaptured() || !g_pInputManager->m_exclusiveLSes.empty())
            return true;
        const auto surface = Desktop::View::CWLSurface::fromResource(g_pSeatManager->m_state.keyboardFocus.lock());
        return surface && Desktop::View::CLayerSurface::fromView(surface->view());
    }

    PHLMONITOR targetMonitor() {
        if (auto m = State::monitorState()->query().vec(g_pInputManager->getMouseCoordsInternal()).run())
            return m;

        if (auto w = Desktop::focusState()->window(); w && w->m_monitor)
            return w->m_monitor.lock();

        const auto& MONITORS = State::monitorState()->monitors();
        return MONITORS.empty() ? nullptr : MONITORS.front();
    }

    // Translate a raw evdev keycode into a layout-independent keysym. The
    // "static" xkb state deliberately ignores active modifiers, so Alt+Shift+Tab
    // still reports Tab and navigation keys behave the same on every layout.
    xkb_keysym_t keysymFor(uint32_t keycode) {
        const auto KEEB = g_pSeatManager->m_keyboard;
        if (!KEEB)
            return XKB_KEY_NoSymbol;

        // m_xkbSymState tracks the layout group but not modifiers, so Alt+Shift+Tab
        // still resolves to Tab and hjkl stay hjkl on every layout.
        if (!KEEB->m_xkbSymState)
            return XKB_KEY_NoSymbol;

        return xkb_state_key_get_one_sym(KEEB->m_xkbSymState, keycode + 8);
    }

    uint32_t currentMods() {
        // Hyprland resolves binds against the union of every keyboard. Reading
        // only the seat's currently preferred keyboard disagrees as soon as a
        // USB or virtual keyboard holds the modifier and another device sends
        // the key, which can make us miss Alt while Hyprland still sees it.
        return g_pInputManager ? g_pInputManager->getModsFromAllKBs() : 0;
    }

    // Keys that belong to the system, not to whatever is on screen.
    //
    // Screenshot, volume, brightness, keyboard backlight, media transport and
    // the rest of the XF86 vendor block are global by nature: they mean the
    // same thing no matter what has focus, and an overlay swallowing them just
    // makes the machine feel broken while it is up. Letting Print through also
    // means the overview and the switcher can be screenshotted at all, which
    // is the only way to show anyone what they look like.
    bool isSystemKey(xkb_keysym_t sym) {
        return systemKey(sym);
    }

    bool isScreenshotKey(xkb_keysym_t sym) {
        return sym == XKB_KEY_Print || sym == XKB_KEY_Sys_Req || sym == XKB_KEY_XF86SelectiveScreenshot;
    }

    // Alt has to stay held while the switcher is open, but that changes which
    // Hyprland binding Print resolves to (Omarchy uses Alt+Print for recording).
    // Invoke the user's ordinary, unmodified screenshot binding directly so
    // the switcher can be captured without hard-coding a distro command here.
    bool dispatchPlainScreenshotBinding() {
        if (!g_pKeybindManager)
            return false;

        const auto SUBMAP = g_pKeybindManager->getCurrentSubmap();

        for (const auto& binding : g_pKeybindManager->m_keybinds) {
            if (!binding || !binding->enabled || binding->modmask != 0 || binding->release || binding->longPress || binding->multiKey)
                continue;
            if (binding->submap != SUBMAP && !binding->submapUniversal)
                continue;

            const auto SYM = xkb_keysym_from_name(binding->key.c_str(), XKB_KEYSYM_CASE_INSENSITIVE);
            if (!isScreenshotKey(SYM))
                continue;

            const auto DISPATCHER = g_pKeybindManager->m_dispatchers.find(binding->handler);
            if (DISPATCHER == g_pKeybindManager->m_dispatchers.end())
                continue;

            return DISPATCHER->second(binding->arg).success;
        }

        return false;
    }

    // The modifier a key is itself, or 0 for an ordinary key.
    uint32_t modifierBitFor(xkb_keysym_t sym) {
        switch (sym) {
        case XKB_KEY_Super_L:
        case XKB_KEY_Super_R:
        case XKB_KEY_Meta_L:
        case XKB_KEY_Meta_R:
            return HL_MODIFIER_META;

        case XKB_KEY_Alt_L:
        case XKB_KEY_Alt_R:
            return HL_MODIFIER_ALT;

        case XKB_KEY_Control_L:
        case XKB_KEY_Control_R:
            return HL_MODIFIER_CTRL;

        case XKB_KEY_Shift_L:
        case XKB_KEY_Shift_R:
            return HL_MODIFIER_SHIFT;

        default:
            return 0;
        }
    }

    // Modifiers as they stand *including* the event being delivered.
    //
    // getModifiers() lags by exactly one event — this callback runs before the
    // device layer folds the key into the xkb state, so a Super press still
    // reads as "no Super" and a Super release still reads as "Super held".
    // Taking it at face value makes the two halves of a keystroke disagree:
    // the Super press gets swallowed while the Super release is passed
    // through, which is the same press/release asymmetry that strands keys.
    uint32_t modsWith(xkb_keysym_t sym, bool pressed) {
        const uint32_t MODS = currentMods();
        const uint32_t BIT  = modifierBitFor(sym);

        if (!BIT)
            return MODS;

        return pressed ? (MODS | BIT) : (MODS & ~BIT);
    }

    bool isOverlayMonitor(const PHLMONITOR& monitor) {
        if (!monitor)
            return false;
        if (switcherLive() && g_switcher->monitor() == monitor)
            return true;
        return liveOverviewOn(monitor) != nullptr;
    }

    bool isExternalUiLayer(const PHLLS& layer) {
        if (!layer || !layer->m_mapped || layer->m_layer != ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY)
            return false;

        // The selector only counts when it lands on an output hyprspace is
        // actually holding; on any other monitor it is somebody else's window.
        const auto MONITOR = layer->m_monitor.lock();
        if (!isOverlayMonitor(MONITOR))
            return false;

        // These are the namespaces used by Omarchy's freeze + selection pair.
        // The geometry fallback keeps the hand-off useful for other screenshot
        // tools without yielding to ordinary notifications.
        if (layer->m_namespace == "hyprpicker" || layer->m_namespace == "selection" || layer->m_namespace == "slurp")
            return true;

        return layer->m_geometry.w >= MONITOR->m_size.x * 0.8 && layer->m_geometry.h >= MONITOR->m_size.y * 0.8;
    }

    bool hasExternalUiLayer() {
        return std::ranges::any_of(Desktop::layerState()->layers(), isExternalUiLayer);
    }

    void damageOverlayMonitors() {
        if (switcherLive()) {
            if (const auto MONITOR = g_switcher->monitor())
                g_pHyprRenderer->damageMonitor(MONITOR);
        }

        for (const auto& o : session().views) {
            if (const auto MONITOR = o->monitor())
                g_pHyprRenderer->damageMonitor(MONITOR);
        }
    }

    void finishExternalUi() {
        if (!g_externalUi.pending && !g_externalUi.active)
            return;

        const bool COMMIT_SWITCHER = g_externalUi.deferredSwitcherCommit && switcherLive() && !(currentMods() & HL_MODIFIER_ALT);

        g_externalUi.pending                = false;
        g_externalUi.active                 = false;
        g_externalUi.deferredSwitcherCommit = false;
        if (g_externalUi.timeout)
            g_externalUi.timeout->updateTimeout(std::nullopt);

        if (COMMIT_SWITCHER)
            g_switcher->close(true);

        damageOverlayMonitors();
    }

    void armExternalUi() {
        g_externalUi.pending = true;

        if (!g_externalUi.timeout) {
            g_externalUi.timeout = makeShared<CEventLoopTimer>(
                std::chrono::seconds(2),
                [](SP<CEventLoopTimer> self, void*) {
                    // A direct/fullscreen capture may not create a selector layer at
                    // all. Do not leave the overlay's input suspended in that case.
                    if (hasExternalUiLayer()) {
                        g_externalUi.pending = false;
                        g_externalUi.active  = true;
                        damageOverlayMonitors();
                    } else
                        finishExternalUi();

                    self->updateTimeout(std::nullopt);
                },
                nullptr);
            g_pEventLoopManager->addTimer(g_externalUi.timeout);
        } else
            g_externalUi.timeout->updateTimeout(std::chrono::seconds(2));
    }

    bool yieldingInput() {
        return g_externalUi.pending || g_externalUi.active || g_pSeatManager->m_seatGrab || PROTO::inputCapture->isCaptured();
    }

    bool ownsPointerInput() {
        return ownsInput() && !yieldingInput() && (session().gestureActive() || !foregroundPointer());
    }

    void onLayerOpened(PHLLS layer) {
        if (!g_externalUi.pending && !g_externalUi.active)
            return;
        if (!isExternalUiLayer(layer))
            return;

        g_externalUi.pending = false;
        g_externalUi.active  = true;
        if (g_externalUi.timeout)
            g_externalUi.timeout->updateTimeout(std::nullopt);
        damageOverlayMonitors();
    }

    void onLayerClosed(PHLLS) {
        if (!g_externalUi.active)
            return;

        // Hyprland emits layer.closed from CLayerSurface::onUnmap immediately
        // before setting m_mapped=false. Checking synchronously still sees the
        // closing selector and can strand the input hand-off indefinitely. The
        // idle turn runs after onUnmap has completed.
        g_externalUi.layerCloseCheck = g_pEventLoopManager->doLaterLock([] {
            if (g_externalUi.active && !hasExternalUiLayer())
                finishExternalUi();
        });
    }

    void destroyOverviews() {
        spaceSelector().close();
        for (const auto& o : session().views) {
            if (const auto MON = o->monitor())
                g_pHyprRenderer->damageMonitor(MON);
        }

        session().stopInput();
        session().views.clear();
        session().restoreVisibility();
        releaseIdleResources();
    }

    void destroyOverviewOn(const PHLMONITOR& monitor) {
        const auto REMOVED = std::erase_if(session().views, [&](const auto& o) { return o->monitor() == monitor; });
        if (REMOVED == 0)
            return;

        if (monitor)
            g_pHyprRenderer->damageMonitor(monitor);
        if (session().views.empty()) {
            session().stopInput();
            session().restoreVisibility();
        }

        releaseIdleResources();
    }

    void reapFinishedOverviews() {
        const auto REMOVED = std::erase_if(session().views, [](const auto& o) {
            if (!o->finished())
                return false;

            if (const auto MON = o->monitor())
                g_pHyprRenderer->damageMonitor(MON);

            return true;
        });

        if (REMOVED > 0) {
            if (session().views.empty())
                session().restoreVisibility();
            releaseIdleResources();
        }
    }

    // Begin the closing animation everywhere. Nothing is torn down here; the
    // instances are reaped once their animations land.
    void closeOverviews() {
        spaceSelector().close();
        session().stopInput();
        for (const auto& o : session().views) {
            if (!o->closing())
                o->close(false);
        }
        hooks::syncKeyboardFocus();
    }

    // The overview is a modal picker, so the moment one of them commits or is
    // dismissed the rest go with it. Leaving half the desktop in overview after
    // a workspace has already been picked is nobody's idea of a result.
    void syncOverviewClose() {
        if (!std::ranges::any_of(session().views, [](const auto& o) { return o->closing(); }))
            return;

        closeOverviews();
    }

    void destroySwitcher() {
        if (!g_switcher)
            return;

        const auto MON = g_switcher->monitor();
        g_switcher.reset();
        session().ownCursor(false);

        if (MON)
            g_pHyprRenderer->damageMonitor(MON);

        releaseIdleResources();
    }

    // ------------------------------------------------------------- input ----

    void onKey(IKeyboard::SKeyEvent event, Event::SCallbackInfo& info) {
        const bool PRESSED = event.state == WL_KEYBOARD_KEY_STATE_PRESSED;

        // A release always mirrors its own press for *cancellation*, whatever
        // the modifiers or the overlay say now. Whether the overlay is told
        // about it is a separate question: the switcher commits on the Alt
        // release, and that Alt press was passed through, so the two decisions
        // cannot share an answer.
        if (!PRESSED) {
            const xkb_keysym_t SYM  = keysymFor(event.keycode);
            const bool         MINE = g_swallowedPresses.erase(event.keycode) > 0;

            if (MINE)
                info.cancelled = true;

            if (yieldingInput()) {
                if (switcherLive() && (SYM == XKB_KEY_Alt_L || SYM == XKB_KEY_Alt_R || SYM == XKB_KEY_Meta_L || SYM == XKB_KEY_Meta_R))
                    g_externalUi.deferredSwitcherCommit = true;
                return;
            }

            if (switcherLive()) {
                g_switcher->onKey(SYM, modsWith(SYM, false), false);

                // Alt released -> commit, exactly like GNOME.
                if (SYM == XKB_KEY_Alt_L || SYM == XKB_KEY_Alt_R || SYM == XKB_KEY_Meta_L || SYM == XKB_KEY_Meta_R)
                    g_switcher->close(true);
            } else if (MINE) {
                if (auto* o = keyboardOverview()) {
                    syncOverviewClose();
                }
            }

            return;
        }

        if (yieldingInput() || foregroundKeyboard())
            return;

        if (!ownsInput())
            return;

        const xkb_keysym_t SYM  = keysymFor(event.keycode);
        const uint32_t     MODS = modsWith(SYM, PRESSED);

        // System keys are never normally the overlay's to eat. Print additionally
        // arms a short hand-off window for the selector layer its binding opens.
        if (isSystemKey(SYM)) {
            if (isScreenshotKey(SYM)) {
                armExternalUi();

                // The switcher necessarily has Alt held, which would make
                // Hyprland run Alt+Print (screen recording on Omarchy). Consume
                // this event and run the configured plain Print binding instead.
                if (switcherLive() && (MODS & HL_MODIFIER_ALT)) {
                    info.cancelled = true;
                    g_swallowedPresses.insert(event.keycode);

                    const bool DISPATCHED = dispatchPlainScreenshotBinding();
                    if (!DISPATCHED) {
                        finishExternalUi();
                        HyprlandAPI::addNotification(PHANDLE, HS_LOG_PREFIX "no usable unmodified Print binding", CHyprColor{1.0, 0.35, 0.2, 1.0}, 4000);
                    }
                }
            }
            return;
        }

        // The actual matcher hook has the event's keyboard and owns overview
        // navigation and binding routing. This listener handles the switcher.
        if (overviewLive() && !switcherLive())
            return;

        // Otherwise the overlay owns the keyboard entirely: nothing reaches
        // keybinds or clients. This event fires before both, and the device
        // layer folds the key into the xkb state either way, so cancelling here
        // cannot leave the compositor's own modifier tracking out of step.
        info.cancelled = true;
        g_swallowedPresses.insert(event.keycode);

        if (switcherLive()) {
            g_switcher->onKey(SYM, MODS, true);
            return;
        }

        if (auto* o = keyboardOverview()) {
            std::string text;
            char        buffer[64]{};
            if (const auto keyboard = g_pSeatManager->m_keyboard.lock(); keyboard && keyboard->m_xkbState) {
                const int length = xkb_state_key_get_utf8(keyboard->m_xkbState, event.keycode + 8, buffer, sizeof(buffer));
                if (length > 0 && length < static_cast<int>(sizeof(buffer)))
                    text.assign(buffer, length);
            }
            inputController().onKey(SYM, MODS, text);
            syncOverviewClose();
        }
    }

    void onMouseMove(Vector2D pos, Event::SCallbackInfo& info) {
        reconcilePanButton();
        reconcileWorkspaceButton();
        if (!ownsInput()) {
            session().ownCursor(false);
            return;
        }
        const bool foreground = !ownsPointerInput();
        session().ownCursor(!foreground);
        if (foreground) {
            session().observePointer(pos);
            session().selection.pointer(std::nullopt, false);
            return;
        }
        info.cancelled = true;
        if (const auto monitor = State::monitorState()->query().vec(pos).run())
            diagnostics::input(monitor->m_id);
        if (switcherLive())
            g_switcher->onMouseMove(pos);
        else {
            spaceSelector().pointer(pos);
            if (spaceSelector().modal()) {
                session().observePointer(pos);
                return;
            }
            session().pointer(pos, true);
        }
    }

    // Scroll belongs to the overlay while one is up. Without this the wheel
    // falls through to whatever sits underneath, so scrolling over the switcher
    // silently scrolls the page behind it.
    void onMouseAxis(IPointer::SAxisEvent event, Event::SCallbackInfo& info) {
        reconcilePanButton();
        reconcileWorkspaceButton();
        if (!ownsPointerInput())
            return;

        info.cancelled = true;
        if (const auto monitor = State::monitorState()->query().vec(g_pInputManager->getMouseCoordsInternal()).run())
            diagnostics::input(monitor->m_id);

        if (session().gestureActive())
            return;

        const SScrollInput SCROLL{
            .delta      = event.delta,
            .value120   = event.deltaDiscrete,
            .timeMs     = event.timeMs,
            .wheel      = event.source == WL_POINTER_AXIS_SOURCE_WHEEL || event.source == WL_POINTER_AXIS_SOURCE_WHEEL_TILT,
            .horizontal = event.axis == WL_POINTER_AXIS_HORIZONTAL_SCROLL,
            .wheelTilt  = event.source == WL_POINTER_AXIS_SOURCE_WHEEL_TILT,
            .finger     = event.source == WL_POINTER_AXIS_SOURCE_FINGER,
        };

        if (spaceSelector().modal())
            return;

        if (session().helpActive()) {
            session().helpOverlay()->scroll(SCROLL);
            return;
        }

        if (switcherLive()) {
            if (!SCROLL.horizontal)
                g_switcher->onScroll(SCROLL);
        } else if (session().zoomScroll(SCROLL, g_pInputManager->getMouseCoordsInternal())) {
            return;
        } else if (session().windowViewActive()) {
            session().windowBoard()->scroll(SCROLL, g_pInputManager->getMouseCoordsInternal());
        } else if (auto* o = pointerOverview()) {
            o->onScroll(SCROLL);
        }
    }

    void onMouseButton(IPointer::SButtonEvent event, Event::SCallbackInfo& info) {
        constexpr uint32_t RMB = 0x111;
        constexpr uint32_t MMB = 0x112;
        reconcilePanButton();
        reconcileWorkspaceButton();
        const bool PRESSED      = event.state == WL_POINTER_BUTTON_STATE_PRESSED;
        const bool pointerOwned = ownsPointerInput();
        // A new outside press hands the aggregate button back to the seat,
        // even if detach/reattach hid the old release between input callbacks.
        if (PRESSED && event.button == RMB && g_panButtonTracked && !pointerOwned) {
            session().cancelPan();
            g_mouseButtons.orphan(RMB);
            g_panConnectionsValid = {};
            g_panButtonTracked    = false;
        }
        if (PRESSED)
            g_mouseButtons.preparePress(event.button);
        const bool captured = g_mouseButtons.captured(event.button);
        const bool panPress = PRESSED && event.button == RMB && currentMods() == 0 && !switcherLive() && session().zoomHeld() && config::overviewWheelZoom();
        // Native bookkeeping follows this cancellable callback. Do not take
        // over a new grip while a native button gesture still owns its release.
        const auto workspaceMods  = config::overviewWorkspaceDragModifiers();
        const bool workspacePress = PRESSED && event.button == 0x110 && workspaceMods != 0 && currentMods() == workspaceMods && !switcherLive();
        const bool OWNS_INPUT     = pointerOwned && !((panPress || workspacePress) && !captured && g_pInputManager->hasHeldButtons());

        if (!PRESSED && event.button == RMB)
            session().releaseMousePan();

        if (!g_mouseButtons.consume(event.button, PRESSED, OWNS_INPUT))
            return;

        info.cancelled = true;
        if (panPress && !captured && OWNS_INPUT) {
            g_panButtonTracked    = true;
            g_panConnectionsValid = hooks::pointerConnectionGuard();
        }
        reconcilePanButton();
        reconcileWorkspaceButton();
        if (!OWNS_INPUT)
            return;
        if (panPress && !g_panConnectionsValid)
            return;
        // A captured press cannot begin another gesture before its release.
        if (PRESSED && (event.button == RMB || event.button == MMB || workspacePress) && captured)
            return;
        if (const auto monitor = State::monitorState()->query().vec(g_pInputManager->getMouseCoordsInternal()).run())
            diagnostics::input(monitor->m_id);

        if (switcherLive()) {
            g_switcher->onMouseButton(event.button, PRESSED);
            return;
        }

        if (spaceSelector().button(event.button, PRESSED, currentMods(), g_pInputManager->getMouseCoordsInternal()))
            return;

        if (session().button(event.button, PRESSED, currentMods())) {
            if (PRESSED && event.button == 0x110 && session().workspaceDrag) {
                g_workspaceButtonTracked    = true;
                g_workspaceConnectionsValid = session().workspaceDrag->connectionsValid;
            }
            return;
        }

        if (auto* o = pointerOverview()) {
            o->onMouseButton(event.button, PRESSED, currentMods());
            syncOverviewClose();
        } else if (PRESSED && overviewLive()) {
            // Clicking an output that has no overview of its own — only
            // reachable with all_monitors off — dismisses, exactly like
            // clicking the empty space inside one.
            closeOverviews();
        }
    }

    // ------------------------------------------------------------ render ----

    void onRenderPreChecks(PHLMONITOR monitor) {
        if (!overlaysAllowed() || !monitor || (!overviewOn(monitor) && !(g_switcher && g_switcher->monitor() == monitor)))
            return;

        // A solitary fullscreen client bypasses the workspace render stages.
        // Clear it before direct scanout and tearing checks so visible overlays,
        // including their closing frames, go through the ordinary render pass.
        // Hyprland recomputes this candidate on the next monitor frame.
        monitor->m_solitaryClient.reset();
    }

    void onRenderPre(PHLMONITOR monitor) {
        reconcilePanButton();
        reconcileWorkspaceButton();
        diagnostics::enable(config::diagnosticsEnabled());
        diagnostics::CFrame measured{monitor && (overviewOn(monitor) || (g_switcher && g_switcher->monitor() == monitor)) ? monitor->m_id : -1};
        if (!overlaysAllowed())
            return;
        hooks::syncKeyboardFocus();
        if (overviewLive()) {
            const bool own = ownsPointerInput();
            if (own != session().cursorOwned()) {
                session().ownCursor(own);
                if (own)
                    session().pointer(g_pInputManager->getMouseCoordsInternal());
                else
                    session().selection.pointer(std::nullopt, false);
            }
        }
        session().validateWorkspaceDrag();
        session().validateWorkspaceSettle();
        if (session().workspaceDrag && yieldingInput())
            session().cancelWorkspaceDrag();
        if (session().drag.active() && (!session().drag.window || !session().drag.window->m_isMapped))
            session().cancelDrag();
        if (session().pendingResize && (!session().pendingResize->window || !session().pendingResize->window->m_isMapped))
            session().cancelDrag();
        if (g_switcher && !g_switcher->closing() && g_switcher->monitor() == monitor)
            g_switcher->refreshWindows();

        // Reap finished overlays before anything else touches them.
        reapFinishedOverviews();
        session().reconcileVisibility();
        if (g_switcher && g_switcher->finished())
            destroySwitcher();

        if (!monitor)
            return;

        const bool OWNS_MONITOR = overviewOn(monitor) != nullptr || (g_switcher && g_switcher->monitor() == monitor);

        // The overlays repaint the whole output every frame and (for the
        // overview) occlude everything under them. Damage tracking alone leaves
        // stale content from older buffers in the swapchain, so ask for complete
        // frames while either overlay is up.
        if (OWNS_MONITOR)
            monitor->m_forceFullFrames = 2;

        if (auto* o = overviewOn(monitor))
            o->prepareFrame();
        session().refreshPointerTarget(monitor);
    }

    void onRenderStage(eRenderStage stage) {
        if (stage == RENDER_BEGIN) {
            const auto monitor         = g_pHyprRenderer->m_renderData.pMonitor.lock();
            diagnostics::renderMonitor = monitor ? monitor->m_id : -1;
        } else if (stage == RENDER_POST)
            diagnostics::finish();
        if (!overlaysAllowed() || !active())
            return;

        // Hidden real windows no longer request the wallpaper blur themselves.
        // Request it before Hyprland queues its usual pre-blur pass, and only
        // when a preview needs it. Hyprland still controls dirty tracking and
        // whether blur optimizations are enabled.
        if (stage == RENDER_POST_WALLPAPER) {
            if (const auto MONITOR = g_pHyprRenderer->m_renderData.pMonitor.lock()) {
                if (const auto* o = overviewOn(MONITOR); o && (o->needsBlur() || (session().windowBoard() && session().windowBoard()->needsBlur(MONITOR))))
                    MONITOR->m_blurFBShouldRender = true;
            }
            return;
        }

        // Foreground layers and both cursor paths are queued afterward.
        if (stage != RENDER_POST_WINDOWS)
            return;

        const auto MONITOR = g_pHyprRenderer->m_renderData.pMonitor.lock();
        if (!MONITOR)
            return;

        // Add ordinary elements to the pass being built rather than drawing
        // immediately. In particular, an empty overview still contributes its
        // backdrop rect directly; it cannot disappear because a custom wrapper
        // was simplified or never expanded.
        if (auto* o = overviewOn(MONITOR)) {
            auto* board = session().windowBoard();
            if (!board || !board->rendering() || board->progress() < 0.999F || o->closing()) {
                auto elements = o->buildPass();
                for (auto& element : elements)
                    g_pHyprRenderer->m_renderPass.add(std::move(element));
            }
            if (board && board->rendering()) {
                auto elements = board->buildPass(MONITOR);
                for (auto& element : elements)
                    g_pHyprRenderer->m_renderPass.add(std::move(element));
            }
        }

        if (g_switcher && g_switcher->monitor() == MONITOR)
            g_pHyprRenderer->m_renderPass.add(makeUnique<CSwitcherPassElement>(g_switcher.get()));

        for (auto& element : spaceSelector().buildPass(MONITOR))
            g_pHyprRenderer->m_renderPass.add(std::move(element));

        if (session().helpActive())
            for (auto& element : session().helpOverlay()->buildPass(MONITOR))
                g_pHyprRenderer->m_renderPass.add(std::move(element));
        for (auto& element : inputController().buildPass(MONITOR))
            g_pHyprRenderer->m_renderPass.add(std::move(element));

        // Some Waybar configurations use the bottom layer. Requeue those
        // panels through the native renderer above the overview's backdrop.
        // Top/overlay panels and all popups are already queued afterward.
        if (overviewOn(MONITOR) || (g_switcher && g_switcher->monitor() == MONITOR))
            hooks::renderPanels(MONITOR);
    }

    // Restore the active space after the compositor's hotplug placement,
    // including the part it defers to the next idle pass. A newer request
    // replaces the pending one, so a burst of output events restores once.
    void scheduleSpaceTopology() {
        g_spaceTopology = g_pEventLoopManager->doLaterLock([] { spaces::topologyChanged(); });
    }

    void onMonitorRemoved(PHLMONITOR monitor) {
        if (monitor) {
            diagnostics::inputs.erase(monitor->m_id);
            diagnostics::lastFrames.erase(monitor->m_id);
            diagnostics::prepared.erase(monitor->m_id);
        }
        session().monitorRemoved(monitor);
        destroyOverviewOn(monitor);
        if (g_switcher && g_switcher->monitor() == monitor)
            destroySwitcher();
        spaceSelector().refresh();
        scheduleSpaceTopology();
    }

    // -------------------------------------------------------- dispatchers ----

    SDispatchResult dispatchOverview(std::string args) {
        diagnostics::enable(config::diagnosticsEnabled());
        // An already-open overview toggles closed, which makes a single Super
        // binding behave the way people expect — and it closes every monitor's,
        // wherever the pointer happens to be sitting, so the set that opened
        // together leaves together. An overview that is mid-close does not count
        // as open, otherwise a quick second press would be swallowed instead of
        // reopening.

        if (args == "off") {
            closeOverviews();
            return {.success = true};
        }
        if (!overlaysAllowed())
            return {.success = false, .error = "hyprspace: session is locked"};

        if (overviewLive()) {
            if (args != "on") {
                if (session().windowViewActive()) {
                    session().commitWindowView();
                    return {.success = true};
                }
                // Snapshot the destination's displayed camera before input
                // teardown releases held zoom or a pan grip.
                if (!session().gestureActive() && session().selection.command()) {
                    if (auto* destination = session().keyboardView())
                        // An unchanged toggle is a peek: retain native focus
                        // and the pointer instead of committing/warping again.
                        destination->close(!session().selectionUnchanged());
                    for (const auto& view : session().views)
                        view->close(false);
                    session().stopInput();
                } else
                    closeOverviews();
            }
            return {.success = true};
        }

        if (g_switcher)
            destroySwitcher();

        // Tear the closing instances down *before* building the new ones: the
        // overview parks the real windows at zero alpha and restores them in its
        // destructor, so overlapping lifetimes would let the new instance record
        // the hidden value as the one to restore.
        destroyOverviews();

        if (config::overviewAllMonitors()) {
            // Every output enters the overview together. A monitor with nothing
            // on it still gets one: a screen left bright and live beside the
            // ones that dimmed reads as a glitch rather than as emptiness.
            for (const auto& MONITOR : State::monitorState()->monitors()) {
                if (MONITOR && MONITOR->m_enabled && !MONITOR->isMirror()) {
                    diagnostics::input(MONITOR->m_id);
                    session().views.push_back(std::make_unique<COverview>(MONITOR));
                }
            }
        } else if (const auto MONITOR = targetMonitor()) {
            diagnostics::input(MONITOR->m_id);
            session().views.push_back(std::make_unique<COverview>(MONITOR));
        }

        if (session().views.empty())
            return {.success = false, .error = "hyprspace: no monitor"};

        session().begin();

        return {.success = true};
    }

    SDispatchResult dispatchSidebar(std::string args) {
        if (!args.empty() && args != "toggle" && args != "on" && args != "off")
            return {.success = false, .error = "hyprspace: sidebar accepts on, off or toggle"};
        if (!overlaysAllowed())
            return {.success = false, .error = "hyprspace: session is locked"};
        if (!spaces::enabled())
            return {.success = false, .error = "hyprspace: spaces are disabled"};
        if (args == "off") {
            if (spaceSelector().sidebarVisible())
                spaceSelector().toggleSidebar();
            return {.success = true};
        }
        if (!overviewLive())
            return {.success = false, .error = "hyprspace: sidebar requires an open overview"};
        if (args != "on" || !spaceSelector().sidebarVisible())
            spaceSelector().toggleSidebar(targetMonitor());
        return {.success = true};
    }

    SDispatchResult dispatchSwitch(std::string args) {
        if (!overlaysAllowed())
            return {.success = false, .error = "hyprspace: session is locked"};
        const bool FORWARD = args != "prev" && args != "backward";

        closeOverviews();

        if (g_switcher && !g_switcher->closing()) {
            g_switcher->advance(FORWARD);
            return {.success = true};
        }

        const auto MONITOR = targetMonitor();
        if (!MONITOR)
            return {.success = false, .error = "hyprspace: no monitor"};

        destroySwitcher();

        auto sw = std::make_unique<CSwitcher>(MONITOR, FORWARD);
        if (sw->empty())
            return {.success = true}; // nothing to switch between

        g_switcher = std::move(sw);
        session().ownCursor(true);

        // If the dispatcher was reached without Alt held (e.g. bound to a plain
        // key), there will never be an Alt release to commit on. Fall back to
        // committing on Enter/click, which onKey already handles.
        return {.success = true};
    }

    SDispatchResult dispatchEmptyWorkspace(std::string args) {
        if (!args.empty())
            return {.success = false, .error = "hyprspace: emptyworkspace takes no arguments"};
        if (!overlaysAllowed())
            return {.success = false, .error = "hyprspace: session is locked"};
        return session().emptyWorkspace();
    }

    SDispatchResult dispatchWindowView(std::string args) {
        return session().windowView(args);
    }

    SDispatchResult dispatchCloseWorkspace(std::string args) {
        if (!args.empty())
            return {.success = false, .error = "hyprspace: closeworkspace takes no arguments"};
        return session().closeWorkspace();
    }
    SDispatchResult dispatchHelp(std::string args) {
        return session().help(args);
    }

    SDispatchResult dispatchLayoutCycle(std::string) {
        if (overviewLive() && !foregroundKeyboard())
            if (const auto target = session().selection.command())
                hooks::atDesktopPoint(session().desktopPoint(*target), [] { session().establishTarget(); });
        const auto mon    = Desktop::focusState()->monitor();
        const auto target = overviewLive() ? session().selection.command() : std::nullopt;
        const auto ws =
            target ? session().workspace(*target) : (mon ? (mon->m_activeSpecialWorkspace ? mon->m_activeSpecialWorkspace : mon->m_activeWorkspace) : nullptr);
        if (!ws || !ws->m_space || !ws->m_space->algorithm())
            return {.success = false, .error = "hyprspace: no workspace for layout cycle"};
        const auto&            tiled = ws->m_space->algorithm()->tiledAlgo();
        const auto             name  = Layout::Supplementary::algoMatcher()->getNameForTiledAlgo(&typeid(*tiled.get()));
        const auto             next  = name == "dwindle" ? "scrolling" : "dwindle";
        Config::CWorkspaceRule rule;
        rule.m_workspaceString = ws->getConfigName();
        rule.m_workspaceName   = ws->m_name;
        rule.m_workspaceId     = ws->m_id;
        rule.m_layout          = next;
        Config::workspaceRuleMgr()->replaceOrAdd(std::move(rule));
        Config::Supplementary::refresher()->scheduleRefresh(Config::Supplementary::REFRESH_MONITOR_STATES | Config::Supplementary::REFRESH_WINDOW_STATES);
        session().damage();
        return {};
    }

    int dispatchFromLua(lua_State* state, SDispatchResult (*dispatcher)(std::string)) {
        const auto result = dispatcher(luaL_optstring(state, 1, ""));
        lua_createtable(state, 0, 2);
        lua_pushboolean(state, result.success);
        lua_setfield(state, -2, "ok");
        if (!result.success) {
            lua_pushlstring(state, result.error.data(), result.error.size());
            lua_setfield(state, -2, "error");
        }
        return 1;
    }

    SDispatchResult dispatchClose(std::string) {
        closeOverviews();
        if (g_switcher)
            g_switcher->close(false);
        return {.success = true};
    }

} // namespace

bool hyprspace::overlaysAllowed() {
    return !g_sessionLocked;
}

APICALL EXPORT std::string PLUGIN_API_VERSION() {
    return HYPRLAND_API_VERSION;
}

APICALL EXPORT PLUGIN_DESCRIPTION_INFO PLUGIN_INIT(HANDLE handle) {
    PHANDLE = handle;

    // __hyprland_api_get_hash() resolves to the running compositor's symbol;
    // __hyprland_api_get_client_hash() is inline in the headers and so carries
    // the ABI string this plugin was compiled against. Both cover the commit
    // hash *and* the hypr* library versions. A mismatch would crash the session
    // later, so refuse to load now.
    const std::string RUNNING = __hyprland_api_get_hash();
    const std::string BUILT   = __hyprland_api_get_client_hash();

    if (RUNNING != BUILT) {
        HyprlandAPI::addNotification(PHANDLE, HS_LOG_PREFIX "built for " + BUILT + " but Hyprland is " + RUNNING + " — rebuild with `make && make install`",
                                     CHyprColor{1.0, 0.2, 0.2, 1.0}, 10000);
        throw std::runtime_error("[hyprspace] Hyprland ABI mismatch, rebuild the plugin");
    }

    if (!BUILT.starts_with("efb50993780079460b0cbed1363e2166a2de1d9f_"))
        throw std::runtime_error("[hyprspace] interactive hooks require Hyprland 0.56.2; see docs/interactive.md");

    g_sessionLocked   = g_pSessionLockManager->isSessionLocked();
    g_overviewSession = std::make_unique<COverviewSession>();
    config::registerAll();
    spaces::initialize();
    spaces::setTransitionCallbacks(
        [] {
            if (!g_spacePending) {
                g_spacePending = true;
                g_spaceReopen  = overviewLive();
                g_spaceOverviewMonitors.clear();
                for (const auto& view : session().views)
                    if (!view->closing())
                        g_spaceOverviewMonitors.emplace_back(view->monitor());
            }
            spaceSelector().close();
            hooks::suspendOverviewKeys();
            session().stopInput();
            session().selection.clear();
            session().restoreVisibility();
            if (g_switcher)
                g_switcher->close(false);
        },
        [] {
            g_spaceRebuild = g_pEventLoopManager->doLaterLock([] {
                g_spacePending      = false;
                const bool reopen   = g_spaceReopen && overviewLive() && overlaysAllowed();
                const auto monitors = g_spaceOverviewMonitors;

                g_spaceReopen = false;
                g_spaceOverviewMonitors.clear();
                destroyOverviews();
                destroySwitcher();
                if (!reopen)
                    return;
                for (const auto& reference : monitors)
                    if (const auto monitor = reference.lock(); monitor && monitor->m_enabled && !monitor->isMirror())
                        session().views.push_back(std::make_unique<COverview>(monitor));
                if (session().views.empty())
                    return;
                session().begin();

                spaceSelector().refresh();
            });
        });

    HyprlandAPI::addDispatcherV2(PHANDLE, "hyprspace:overview", dispatchOverview);
    HyprlandAPI::addDispatcherV2(PHANDLE, "hyprspace:sidebar", dispatchSidebar);
    HyprlandAPI::addDispatcherV2(PHANDLE, "hyprspace:switch", dispatchSwitch);
    HyprlandAPI::addDispatcherV2(PHANDLE, "hyprspace:close", dispatchClose);
    HyprlandAPI::addDispatcherV2(PHANDLE, "hyprspace:layoutcycle", dispatchLayoutCycle);
    HyprlandAPI::addDispatcherV2(PHANDLE, "hyprspace:emptyworkspace", dispatchEmptyWorkspace);
    HyprlandAPI::addDispatcherV2(PHANDLE, "hyprspace:closeworkspace", dispatchCloseWorkspace);
    HyprlandAPI::addDispatcherV2(PHANDLE, "hyprspace:windowview", dispatchWindowView);
    HyprlandAPI::addDispatcherV2(PHANDLE, "hyprspace:help", dispatchHelp);
    HyprlandAPI::addDispatcherV2(PHANDLE, "hyprspace:space", [](std::string args) { return spaces::dispatch(args); });
    HyprlandAPI::addDispatcherV2(PHANDLE, "hyprspace:movetospace", [](std::string args) { return spaces::move(args); });

    if (Config::mgr()->type() == Config::CONFIG_LUA) {
        HyprlandAPI::addLuaFunction(PHANDLE, "hyprspace", "overview", [](lua_State* state) { return dispatchFromLua(state, dispatchOverview); });
        HyprlandAPI::addLuaFunction(PHANDLE, "hyprspace", "sidebar", [](lua_State* state) { return dispatchFromLua(state, dispatchSidebar); });
        HyprlandAPI::addLuaFunction(PHANDLE, "hyprspace", "switch", [](lua_State* state) { return dispatchFromLua(state, dispatchSwitch); });
        HyprlandAPI::addLuaFunction(PHANDLE, "hyprspace", "layoutcycle", [](lua_State* state) { return dispatchFromLua(state, dispatchLayoutCycle); });
        HyprlandAPI::addLuaFunction(PHANDLE, "hyprspace", "emptyworkspace", [](lua_State* state) { return dispatchFromLua(state, dispatchEmptyWorkspace); });
        HyprlandAPI::addLuaFunction(PHANDLE, "hyprspace", "closeworkspace", [](lua_State* state) { return dispatchFromLua(state, dispatchCloseWorkspace); });
        HyprlandAPI::addLuaFunction(PHANDLE, "hyprspace", "windowview", [](lua_State* state) { return dispatchFromLua(state, dispatchWindowView); });
        HyprlandAPI::addLuaFunction(PHANDLE, "hyprspace", "help", [](lua_State* state) { return dispatchFromLua(state, dispatchHelp); });
        HyprlandAPI::addLuaFunction(PHANDLE, "hyprspace", "space",
                                    [](lua_State* state) { return dispatchFromLua(state, [](std::string args) { return spaces::dispatch(args); }); });
        HyprlandAPI::addLuaFunction(PHANDLE, "hyprspace", "movetospace",
                                    [](lua_State* state) { return dispatchFromLua(state, [](std::string args) { return spaces::move(args); }); });
        HyprlandAPI::addLuaFunction(PHANDLE, "hyprspace", "close", [](lua_State* state) { return dispatchFromLua(state, dispatchClose); });
    }

    auto& bus = Event::bus()->m_events;

    g_listeners.key             = bus.input.keyboard.key.listen(onKey);
    g_listeners.mouseMove       = bus.input.mouse.move.listen(onMouseMove);
    g_listeners.mouseButton     = bus.input.mouse.button.listen(onMouseButton);
    g_listeners.mouseAxis       = bus.input.mouse.axis.listen(onMouseAxis);
    g_listeners.renderPreChecks = bus.render.preChecks.listen(onRenderPreChecks);
    g_listeners.renderPre       = bus.render.pre.listen(onRenderPre);
    g_listeners.renderStage     = bus.render.stage.listen(onRenderStage);
    g_listeners.monitorRemoved  = bus.monitor.removed.listen(onMonitorRemoved);
    g_listeners.monitorPreAdded = bus.monitor.preAdded.listen([](PHLMONITOR) {
        // An output can be announced and then left disabled without an added
        // event. The restore still has to end the hotplug window it opened.
        scheduleSpaceTopology();
    });
    g_listeners.monitorAdded    = bus.monitor.added.listen([](PHLMONITOR mon) {
        if (overviewLive() && config::overviewAllMonitors() && !mon->isMirror() && !overviewOn(mon))
            session().views.push_back(std::make_unique<COverview>(mon));
        scheduleSpaceTopology();
    });
    g_listeners.workspaceActive = bus.workspace.active.listen([](PHLWORKSPACE workspace) {
        // Direct Lua actions used by panels do not pass through the legacy
        // dispatcher wrapper. Follow their completed native focus update so
        // overview dismissal cannot commit its previous workspace again.
        if (!workspace || !overviewLive() || spaces::internal() || g_spacePending || hooks::mappingPointer() || session().gestureActive() || session().pendingResize)
            return;
        g_nativeWorkspaceSelection = g_pEventLoopManager->doLaterLock([] {
            if (overlaysAllowed() && overviewLive() && !g_spacePending && !session().gestureActive() && !session().pendingResize)
                session().followKeyboardFocus();
        });
    });
    g_listeners.configReloaded  = bus.config.reloaded.listen([] {
        hooks::reconcileDispatchers();
        spaces::reconcile();
        spaceSelector().refresh();
        scheduleSpaceTopology();
        session().cancelZoom();
        if (session().helpActive())
            session().helpOverlay()->refresh(true);
        session().cancelWorkspaceDrag();
        session().cancelWorkspaceSettle();
        if (g_panButtonTracked)
            g_mouseButtons.orphan(0x111);
        reconcilePanButton();
        reconcileWorkspaceButton();
        textures().invalidate();
        if (g_switcher)
            g_switcher->reconfigure();
    });
    g_listeners.layerOpened     = bus.layer.opened.listen(onLayerOpened);
    g_listeners.layerClosed     = bus.layer.closed.listen(onLayerClosed);

    g_listeners.sessionLock   = g_pSessionLockManager->m_events.lock.listen([] {
        g_sessionLocked = true;
        destroyOverviews();
        destroySwitcher();
        finishExternalUi();
        launch::clear();
    });
    g_listeners.sessionUnlock = g_pSessionLockManager->m_events.unlock.listen([] { g_sessionLocked = false; });
    try {
        hooks::install([] { return overlaysAllowed() && overviewLive() && !switcherLive() && !yieldingInput() && !foregroundKeyboard(); },
                       [] { return overlaysAllowed() && overviewLive() && !switcherLive() && !yieldingInput(); },
                       [](PHLMONITOR monitor) { return overlaysAllowed() && isOverlayMonitor(monitor) && !yieldingInput(); });
        spacehooks::install();
        installCaptureHooks();
        launch::install();
        spaces::topologyChanged();
    } catch (...) {
        // Hyprland ejects a plugin whose init throws without calling
        // PLUGIN_EXIT. Nothing installed above may outlive the library: the
        // launch socket's event source and timer, the activation callbacks,
        // the hooks, the deferred space restores and the bus listeners.
        launch::uninstall();
        uninstallCaptureHooks();
        g_spaceRebuild.reset();
        g_spaceTopology.reset();
        g_nativeWorkspaceSelection.reset();
        spaces::setTransitionCallbacks({}, {});
        spacehooks::uninstall();
        spaces::shutdown();
        hooks::uninstall();
        g_listeners = {};
        g_overviewSession.reset();
        throw;
    }

    // Filesystem discovery starts early but never runs on the compositor thread.
    // In the unlikely event Alt+Tab wins the race, it gets instant placeholders
    // which are replaced as soon as the index is ready.
    startIconDiscovery();

    // Hyprland parses the config before it finishes loading plugins, so any
    // `bind = ..., hyprspace:overview` in that same config is rejected with
    // "invalid dispatcher". Queue a reload now that the dispatchers exist; the
    // second pass registers them. This cannot loop, because a plugin is never
    // initialised twice.
    HyprlandAPI::reloadConfig();

    return {"hyprspace", "Live workspace overview and GNOME-style Alt+Tab switcher", "hyprspace", VERSION};
}

APICALL EXPORT void PLUGIN_EXIT() {
    // Hyprland retains the last pass until the next frame begins. Destroy every
    // element whose virtual methods live in this plugin before it is unmapped.
    g_pHyprRenderer->m_renderPass.removeAllOfType("hyprspace::CWindowPreviewPassElement");
    g_pHyprRenderer->m_renderPass.removeAllOfType("hyprspace::CSwitcherPassElement");

    destroyOverviews();
    destroySwitcher();

    launch::uninstall();
    uninstallCaptureHooks();
    diagnostics::enable(false);
    g_spaceRebuild.reset();
    g_spaceTopology.reset();
    g_nativeWorkspaceSelection.reset();
    g_spaceOverviewMonitors.clear();
    g_spaceReopen  = false;
    g_spacePending = false;
    spaces::setTransitionCallbacks({}, {});
    spacehooks::uninstall();
    spaces::shutdown();
    hooks::uninstall();
    g_listeners = {};
    g_overviewSession.reset();
    g_swallowedPresses.clear();
    g_mouseButtons.clear();
    g_panConnectionsValid = {};
    g_panButtonTracked    = false;
    if (g_externalUi.timeout)
        g_pEventLoopManager->removeTimer(g_externalUi.timeout);
    g_externalUi.layerCloseCheck.reset();
    g_externalUi.timeout.reset();
    g_externalUi = {};

    textures().invalidate();
    finishIconDiscovery();
}
