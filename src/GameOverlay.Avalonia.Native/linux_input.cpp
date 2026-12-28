#include "linux_input.h"

#include "log.h"
#include "shared_state.h"

#include <atomic>
#include <cstdlib>
#include <thread>

#include <dlfcn.h>
#include <sys/select.h>

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <xcb/xcb.h>   // types only; entry points are loaded at run time

namespace overlay {
namespace {

// All Xlib access to g_dpy happens on the input thread. The render thread only
// ever sets the atomics below, so no Xlib locking is needed.
Display*              g_dpy = nullptr;
std::thread           g_thread;
std::atomic<bool>     g_running{false};
std::atomic<bool>     g_wantCapture{false};
std::atomic<uint64_t> g_gameWindow{0};
bool                  g_grabbed = false;   // input-thread only
Window                g_grabbedWindow = 0; // input-thread only
bool                  g_pointerHeld = false; // input-thread only: pointer part of the grab

// The grab requests go through XCB rather than Xlib. An Xlib request that fails
// (BadWindow when WINE has destroyed the window, say) is reported to the
// process's one X error handler, which in a WINE game is WINE's and ends in
// Xlib's default handler: it exits the game. A checked XCB request returns its
// error to the caller instead, and needs no process-wide handler swapped in
// under WINE's threads. libX11-xcb / libxcb are loaded at run time (both are
// loaded in any game that uses GLX already), so neither payload links them;
// without them, capture is simply unavailable.
struct XcbFns {
    xcb_connection_t* (*GetConnection)(Display*) = nullptr;
    xcb_grab_keyboard_cookie_t (*GrabKeyboard)(xcb_connection_t*, uint8_t, xcb_window_t,
                                               xcb_timestamp_t, uint8_t, uint8_t) = nullptr;
    xcb_grab_keyboard_reply_t* (*GrabKeyboardReply)(xcb_connection_t*, xcb_grab_keyboard_cookie_t,
                                                    xcb_generic_error_t**) = nullptr;
    xcb_grab_pointer_cookie_t (*GrabPointer)(xcb_connection_t*, uint8_t, xcb_window_t, uint16_t,
                                             uint8_t, uint8_t, xcb_window_t, xcb_cursor_t,
                                             xcb_timestamp_t) = nullptr;
    xcb_grab_pointer_reply_t* (*GrabPointerReply)(xcb_connection_t*, xcb_grab_pointer_cookie_t,
                                                  xcb_generic_error_t**) = nullptr;
    xcb_void_cookie_t (*UngrabKeyboard)(xcb_connection_t*, xcb_timestamp_t) = nullptr;
    xcb_void_cookie_t (*UngrabPointer)(xcb_connection_t*, xcb_timestamp_t) = nullptr;
    int (*Flush)(xcb_connection_t*) = nullptr;
    bool ok = false;
};

XcbFns LoadXcb() {
    XcbFns f;
    void* x11xcb = dlopen("libX11-xcb.so.1", RTLD_LAZY | RTLD_LOCAL);
    void* xcb = dlopen("libxcb.so.1", RTLD_LAZY | RTLD_LOCAL);
    if (!x11xcb || !xcb) return f;
    f.GetConnection     = reinterpret_cast<decltype(f.GetConnection)>(dlsym(x11xcb, "XGetXCBConnection"));
    f.GrabKeyboard      = reinterpret_cast<decltype(f.GrabKeyboard)>(dlsym(xcb, "xcb_grab_keyboard"));
    f.GrabKeyboardReply = reinterpret_cast<decltype(f.GrabKeyboardReply)>(dlsym(xcb, "xcb_grab_keyboard_reply"));
    f.GrabPointer       = reinterpret_cast<decltype(f.GrabPointer)>(dlsym(xcb, "xcb_grab_pointer"));
    f.GrabPointerReply  = reinterpret_cast<decltype(f.GrabPointerReply)>(dlsym(xcb, "xcb_grab_pointer_reply"));
    f.UngrabKeyboard    = reinterpret_cast<decltype(f.UngrabKeyboard)>(dlsym(xcb, "xcb_ungrab_keyboard"));
    f.UngrabPointer     = reinterpret_cast<decltype(f.UngrabPointer)>(dlsym(xcb, "xcb_ungrab_pointer"));
    f.Flush             = reinterpret_cast<decltype(f.Flush)>(dlsym(xcb, "xcb_flush"));
    f.ok = f.GetConnection && f.GrabKeyboard && f.GrabKeyboardReply && f.GrabPointer &&
           f.GrabPointerReply && f.UngrabKeyboard && f.UngrabPointer && f.Flush;
    return f;
}

XcbFns            g_xcb;              // input-thread only
xcb_connection_t* g_conn = nullptr;   // XCB view of g_dpy

uint32_t MapModifiers(unsigned int state) {
    uint32_t m = 0;
    if (state & ShiftMask)   m |= kModShift;
    if (state & ControlMask) m |= kModControl;
    if (state & Mod1Mask)    m |= kModAlt;
    return m;
}

void Push(const InputEvent& e) {
    if (SharedState* st = GetSharedState()) st->inputSeenCount++;
    PushInputEvent(GetInputRing(), e);
}

void Translate(XEvent& ev) {
    switch (ev.type) {
    case KeyPress:
    case KeyRelease: {
        InputEvent e{};
        e.type = static_cast<uint32_t>(ev.type == KeyPress ? InputEventType::KeyDown
                                                           : InputEventType::KeyUp);
        // The keysym is the platform key code; the host's LinuxKeyMapper turns
        // it into an Avalonia Key.
        e.data = static_cast<uint32_t>(XLookupKeysym(&ev.xkey, 0));
        e.modifiers = MapModifiers(ev.xkey.state);
        Push(e);

        if (ev.type == KeyPress) {
            char buf[16];
            KeySym ignored;
            int n = XLookupString(&ev.xkey, buf, sizeof(buf), &ignored, nullptr);
            for (int i = 0; i < n; i++) {
                unsigned char c = static_cast<unsigned char>(buf[i]);
                if (c >= 0x20 && c != 0x7f) {
                    InputEvent ce{};
                    ce.type = static_cast<uint32_t>(InputEventType::Char);
                    ce.data = c;   // ASCII/Latin-1 as a UTF-16 code unit
                    ce.modifiers = e.modifiers;
                    Push(ce);
                }
            }
        }
        break;
    }
    case ButtonPress:
    case ButtonRelease: {
        InputEvent e{};
        e.x = ev.xbutton.x;
        e.y = ev.xbutton.y;
        e.modifiers = MapModifiers(ev.xbutton.state);
        unsigned int b = ev.xbutton.button;

        if (b == Button4 || b == Button5) {          // vertical wheel
            if (ev.type == ButtonPress) {
                e.type = static_cast<uint32_t>(InputEventType::MouseWheel);
                e.data = static_cast<uint32_t>(b == Button4 ? 120 : -120);
                Push(e);
            }
            break;
        }
        if (b == 6 || b == 7) {                        // horizontal wheel
            if (ev.type == ButtonPress) {
                e.type = static_cast<uint32_t>(InputEventType::MouseHWheel);
                e.data = static_cast<uint32_t>(b == 6 ? -120 : 120);
                Push(e);
            }
            break;
        }

        MouseButton mb = b == Button2 ? MouseButton::Middle
                       : b == Button3 ? MouseButton::Right
                                      : MouseButton::Left;
        e.type = static_cast<uint32_t>(ev.type == ButtonPress ? InputEventType::MouseDown
                                                             : InputEventType::MouseUp);
        e.data = static_cast<uint32_t>(mb);
        Push(e);
        break;
    }
    case MotionNotify: {
        InputEvent e{};
        e.type = static_cast<uint32_t>(InputEventType::MouseMove);
        e.x = ev.xmotion.x;
        e.y = ev.xmotion.y;
        e.modifiers = MapModifiers(ev.xmotion.state);
        Push(e);
        break;
    }
    default:
        break;
    }
}

// Grab status, or -1 when the request failed outright (e.g. BadWindow).
int GrabKeyboard(Window w) {
    xcb_generic_error_t* error = nullptr;
    xcb_grab_keyboard_reply_t* reply = g_xcb.GrabKeyboardReply(
        g_conn, g_xcb.GrabKeyboard(g_conn, 1, static_cast<xcb_window_t>(w), XCB_CURRENT_TIME,
                                   XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC),
        &error);
    int status = reply ? reply->status : -1;
    std::free(reply);
    std::free(error);
    return status;
}

int GrabPointer(Window w) {
    xcb_generic_error_t* error = nullptr;
    xcb_grab_pointer_reply_t* reply = g_xcb.GrabPointerReply(
        g_conn, g_xcb.GrabPointer(g_conn, 1, static_cast<xcb_window_t>(w),
                                  XCB_EVENT_MASK_BUTTON_PRESS | XCB_EVENT_MASK_BUTTON_RELEASE |
                                      XCB_EVENT_MASK_POINTER_MOTION,
                                  XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC, XCB_NONE, XCB_NONE,
                                  XCB_CURRENT_TIME),
        &error);
    int status = reply ? reply->status : -1;
    std::free(reply);
    std::free(error);
    return status;
}

void Ungrab() {
    g_xcb.UngrabKeyboard(g_conn, XCB_CURRENT_TIME);
    g_xcb.UngrabPointer(g_conn, XCB_CURRENT_TIME);
    g_xcb.Flush(g_conn);
}

void ReconcileGrab() {
    if (!g_conn) return;
    bool want = g_wantCapture.load(std::memory_order_relaxed);
    Window w = static_cast<Window>(g_gameWindow.load(std::memory_order_relaxed));

    // WINE can replace the window the game presents to (a mode change, leaving
    // fullscreen): follow it rather than holding a grab on a dead window.
    if (g_grabbed && (!want || w != g_grabbedWindow)) {
        Ungrab();
        g_grabbed = false;
        OVERLAY_LOG("linux input: released grab");
    }

    if (want && g_grabbed && !g_pointerHeld) {
        static int s_tries = 0;
        if (++s_tries % 10 == 0 && GrabPointer(w) == XCB_GRAB_STATUS_SUCCESS) {   // ~1 s
            g_xcb.Flush(g_conn);
            g_pointerHeld = true;
            OVERLAY_LOG("linux input: pointer grab acquired on window 0x%lx", static_cast<unsigned long>(w));
        }
        return;
    }

    if (want && !g_grabbed) {
        if (w == 0) return;
        // A grab can fail (e.g. under XWayland the window must be focused/viewable:
        // GrabNotViewable / AlreadyGrabbed / GrabFrozen, or -1 for a window that no
        // longer exists). Only treat it as held when both succeed; otherwise release
        // any half and retry on the next loop pass.
        int kb = GrabKeyboard(w);
        int ptr = GrabPointer(w);
        // WINE holds its own pointer grab on a fullscreen window (it is how it
        // confines the cursor), and an active grab can't be taken from another
        // client. Keep the keyboard then, rather than grabbing and releasing it
        // every pass (each one a focus change the game sees); the pointer stays
        // with the game until WINE lets it go, retried below.
        if (kb == XCB_GRAB_STATUS_SUCCESS && ptr == XCB_GRAB_STATUS_ALREADY_GRABBED) {
            g_xcb.Flush(g_conn);
            g_grabbed = true;
            g_grabbedWindow = w;
            g_pointerHeld = false;
            OVERLAY_LOG("linux input: grabbed keyboard on window 0x%lx; pointer is grabbed by the game, mouse stays with it",
                        static_cast<unsigned long>(w));
            return;
        }
        if (kb != XCB_GRAB_STATUS_SUCCESS || ptr != XCB_GRAB_STATUS_SUCCESS) {
            if (kb == XCB_GRAB_STATUS_SUCCESS) g_xcb.UngrabKeyboard(g_conn, XCB_CURRENT_TIME);
            if (ptr == XCB_GRAB_STATUS_SUCCESS) g_xcb.UngrabPointer(g_conn, XCB_CURRENT_TIME);
            g_xcb.Flush(g_conn);
            static int s_lastKb = -2, s_lastPtr = -2;
            if (kb != s_lastKb || ptr != s_lastPtr) {   // log state changes, not every retry
                OVERLAY_LOG("linux input: grab failed on window 0x%lx (keyboard=%d pointer=%d); retrying",
                            static_cast<unsigned long>(w), kb, ptr);
                s_lastKb = kb;
                s_lastPtr = ptr;
            }
            return;
        }
        g_xcb.Flush(g_conn);
        g_grabbed = true;
        g_grabbedWindow = w;
        g_pointerHeld = true;
        OVERLAY_LOG("linux input: grabbed keyboard+pointer on window 0x%lx",
                    static_cast<unsigned long>(w));
    }
}

void ThreadMain() {
    int fd = ConnectionNumber(g_dpy);
    while (g_running.load(std::memory_order_relaxed)) {
        ReconcileGrab();

        while (XPending(g_dpy)) {
            XEvent ev;
            XNextEvent(g_dpy, &ev);
            Translate(ev);
        }

        // Sleep until the connection has data or the timeout elapses, so grab
        // requests and shutdown are noticed promptly without busy-waiting.
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(fd, &rfds);
        timeval tv{0, 100 * 1000};   // 100 ms
        select(fd + 1, &rfds, nullptr, nullptr, &tv);
    }

    if (g_grabbed) {
        Ungrab();
        g_grabbed = false;
    }
}

void EnsureStarted() {
    if (g_running.load()) return;
    g_xcb = LoadXcb();
    if (!g_xcb.ok) {
        OVERLAY_LOG("linux input: libX11-xcb/libxcb unavailable; capture unavailable");
        return;
    }
    g_dpy = XOpenDisplay(nullptr);
    if (!g_dpy) {
        OVERLAY_LOG("linux input: XOpenDisplay failed; capture unavailable");
        return;
    }
    g_conn = g_xcb.GetConnection(g_dpy);
    g_running.store(true);
    g_thread = std::thread(ThreadMain);
}

}  // namespace

void EnterLinuxCapture(uint64_t gameWindow) {
    EnsureStarted();
    g_gameWindow.store(gameWindow, std::memory_order_relaxed);
    g_wantCapture.store(true, std::memory_order_relaxed);
}

void SetLinuxCaptureWindow(uint64_t gameWindow) {
    g_gameWindow.store(gameWindow, std::memory_order_relaxed);
}

void LeaveLinuxCapture() {
    g_wantCapture.store(false, std::memory_order_relaxed);
}

void ShutdownLinuxInput() {
    g_wantCapture.store(false, std::memory_order_relaxed);
    if (g_running.exchange(false)) {
        if (g_thread.joinable()) {
            // exit() can be called on the input thread itself (by an X error
            // handler, say), which then runs this from that thread: it can't
            // join itself, so let it go; the process is ending anyway.
            if (g_thread.get_id() == std::this_thread::get_id()) {
                g_thread.detach();
                return;
            }
            g_thread.join();
        }
    }
    if (g_dpy) {
        XCloseDisplay(g_dpy);
        g_dpy = nullptr;
        g_conn = nullptr;
    }
}

namespace {
// Nothing else calls ShutdownLinuxInput, so without this the input thread is
// still joinable when the game exits and g_thread's destructor calls
// std::terminate (SIGABRT on every normal exit once the overlay went
// interactive). Defined after g_thread in this translation unit, so it is
// destroyed first: it stops and joins the thread (the loop wakes every 100 ms)
// before g_thread itself is destroyed.
struct InputShutdownOnUnload {
    ~InputShutdownOnUnload() { ShutdownLinuxInput(); }
} g_inputShutdownOnUnload;
}  // namespace

}  // namespace overlay
