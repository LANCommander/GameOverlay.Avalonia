// linux_payload.cpp - the Linux injected payload entry.
//
// Injection on Linux is LD_PRELOAD, so there is no DllMain and no MinHook: we
// simply export glXSwapBuffers with default visibility, which the dynamic
// loader binds ahead of the real libGL symbol. Each call composites the overlay
// into the back buffer and then forwards to the real glXSwapBuffers via
// RealDlsym(RTLD_NEXT, ...). This is the Linux counterpart of dllmain.cpp +
// opengl_hooks.cpp, but far smaller because interposition needs no trampolines.
//
// Display-only for this first slice: it publishes the swapchain and composites
// host frames, but does not yet capture input (that is the X11 input milestone).

#include "host_liveness.h"
#include "linux_input.h"
#include "log.h"
#include "opengl_glx_renderer.h"
#include "platform/platform.h"
#include "shared_state.h"

#include <cstdint>
#include <cstring>
#include <dlfcn.h>
#include <link.h>
#include <mutex>
#include <unordered_map>

#include <GL/glx.h>
#include <X11/Xlib.h>
#include <EGL/egl.h>   // types only; entry points are resolved via dlsym

// --- The loader's own dlsym ---------------------------------------------------
//
// This payload also interposes dlsym (see the bottom of the file), so its own
// lookups go through RealDlsym, the C library's dlsym, found by version with
// dlvsym (which is not interposed). Called from inside this library, the real
// dlsym's RTLD_NEXT still means "the next definition after this payload".
namespace {
using DlsymFn = void* (*)(void*, const char*);

DlsymFn RealDlsymFn() {
    static DlsymFn real = [] {
        // glibc 2.34 moved dlsym into libc under a new version; older glibcs
        // (and the Steam runtime's, when pressure-vessel uses it) have only the
        // original one, which differs between x86-64 and i386.
        static const char* const versions[] = {"GLIBC_2.34", "GLIBC_2.2.5", "GLIBC_2.0"};
        for (const char* version : versions)
            if (void* fn = dlvsym(RTLD_NEXT, "dlsym", version))
                return reinterpret_cast<DlsymFn>(fn);
        return static_cast<DlsymFn>(nullptr);
    }();
    return real;
}
}  // namespace

static void* RealDlsym(void* handle, const char* name) {
    DlsymFn real = RealDlsymFn();
    return real ? real(handle, name) : nullptr;
}

namespace overlay {
namespace {

platform::SharedMapping g_mapping;
SharedBlock*            g_block = nullptr;
OpenGLGlxRenderer       g_renderer;

uint32_t g_generation = 0;
unsigned g_lastWidth = 0;
unsigned g_lastHeight = 0;
bool         g_initTried = false;
bool         g_capturing = false;
HostLiveness g_hostLive;
uint64_t     g_eglWindow = 0;   // X11 Window from eglCreateWindowSurface

void EnsureInit() {
    if (g_initTried) return;
    g_initTried = true;

    const uint32_t pid = platform::CurrentProcessId();
    g_mapping = platform::MapSharedBlock(pid, sizeof(SharedBlock));
    if (!g_mapping.base) {
        OVERLAY_LOG("linux payload: shared block map failed for pid %u", pid);
        return;
    }
    g_block = static_cast<SharedBlock*>(g_mapping.base);

    g_block->state.gamePid = pid;
    g_block->state.graphicsApi = kGraphicsApiOpenGL;
    // abiVersion + dllAttached last: the host treats them as the "payload live"
    // signal, so everything else must already be in place.
    g_block->state.abiVersion = kAbiVersion;
    g_block->state.dllAttached = 1;

    OVERLAY_LOG("linux payload attached to pid %u (GLX)", pid);
}

// GLX window -> the X window it was created for (glXCreateWindow, hooked below).
// WINE presents through GLX windows; input capture needs the X window behind one.
std::mutex                                g_glxWindowsLock;
std::unordered_map<GLXDrawable, Window>   g_glxWindows;

Window XWindowFor(GLXDrawable drawable) {
    std::lock_guard<std::mutex> lock(g_glxWindowsLock);
    auto it = g_glxWindows.find(drawable);
    return it != g_glxWindows.end() ? it->second : static_cast<Window>(drawable);
}

bool DrawableSize(Display* dpy, GLXDrawable drawable, unsigned& width, unsigned& height) {
    using Fn = void (*)(Display*, GLXDrawable, int, unsigned int*);
    static auto query = reinterpret_cast<Fn>(RealDlsym(RTLD_NEXT, "glXQueryDrawable"));
    if (!query) return false;
    query(dpy, drawable, GLX_WIDTH, &width);
    query(dpy, drawable, GLX_HEIGHT, &height);
    return width > 0 && height > 0;
}

void OnSwap(Display* dpy, GLXDrawable drawable) {
    EnsureInit();
    if (!g_block) return;

    SharedState* state = &g_block->state;

    // Size from GLX, which answers for a GLX window (what WINE presents through)
    // as well as a plain X window, where XGetGeometry only knows X windows. Bump
    // the generation on a size change so the host resizes its overlay surface,
    // exactly like a swapchain resize.
    unsigned width = 0, height = 0;
    if (DrawableSize(dpy, drawable, width, height)) {
        if (width != g_lastWidth || height != g_lastHeight) {
            g_lastWidth = width;
            g_lastHeight = height;
            state->gameWidth = width;
            state->gameHeight = height;
            state->gameHwnd = static_cast<uint64_t>(XWindowFor(drawable));
            state->swapchainGeneration = ++g_generation;
            OVERLAY_LOG("swapchain published: %ux%u drawable=0x%lx window=0x%lx gen=%u",
                        width, height, static_cast<unsigned long>(drawable),
                        static_cast<unsigned long>(state->gameHwnd), g_generation);
        }
    }

    state->presentCount++;

    // Keep the window current: WINE can replace the one a game presents to (a
    // mode change, say) without changing its size. A map lookup, so cheap.
    const Window window = XWindowFor(drawable);
    if (static_cast<uint64_t>(window) != state->gameHwnd) {
        state->gameHwnd = static_cast<uint64_t>(window);
        SetLinuxCaptureWindow(state->gameHwnd);
    }

    // A dead host must not leave the overlay frozen or the game deaf.
    if (!g_hostLive.Alive(state)) {
        if (g_capturing) { LeaveLinuxCapture(); g_capturing = false; }
        OVERLAY_LOG_ONCE("host is not responding; overlay disabled");
        return;
    }

    // Follow the host's capture toggle: grab input away from the game when the
    // overlay becomes interactive, release it when it stops.
    bool wantCapture = state->inputCapture != 0;
    if (wantCapture && !g_capturing) {
        EnterLinuxCapture(state->gameHwnd);
        g_capturing = true;
    } else if (!wantCapture && g_capturing) {
        LeaveLinuxCapture();
        g_capturing = false;
    }

    g_renderer.Render(state, static_cast<int>(g_lastWidth), static_cast<int>(g_lastHeight));
}

// EGL present path (desktop-GL contexts). The GL renderer is API-agnostic, so it
// composites the same way; only the present entry point and the way the surface
// size and window are discovered differ from GLX.
void OnSwapEgl(EGLDisplay dpy, EGLSurface surface) {
    EnsureInit();
    if (!g_block) return;
    SharedState* state = &g_block->state;
    state->presentCount++;

    if (!g_hostLive.Alive(state)) {
        if (g_capturing) { LeaveLinuxCapture(); g_capturing = false; }
        OVERLAY_LOG_ONCE("host is not responding; overlay disabled");
        return;
    }

    static auto querySurface = reinterpret_cast<EGLBoolean (*)(EGLDisplay, EGLSurface, EGLint, EGLint*)>(
        RealDlsym(RTLD_NEXT, "eglQuerySurface"));
    EGLint w = 0, h = 0;
    if (querySurface) {
        querySurface(dpy, surface, EGL_WIDTH, &w);
        querySurface(dpy, surface, EGL_HEIGHT, &h);
    }
    if (w > 0 && h > 0 && (unsigned(w) != g_lastWidth || unsigned(h) != g_lastHeight)) {
        g_lastWidth = w;
        g_lastHeight = h;
        state->gameWidth = w;
        state->gameHeight = h;
        state->gameHwnd = g_eglWindow;
        state->swapchainGeneration = ++g_generation;
        OVERLAY_LOG("egl swapchain published: %ux%u gen=%u", w, h, g_generation);
    }

    if (g_eglWindow != 0) {
        state->gameHwnd = g_eglWindow;
        bool want = state->inputCapture != 0;
        if (want && !g_capturing) { EnterLinuxCapture(g_eglWindow); g_capturing = true; }
        else if (!want && g_capturing) { LeaveLinuxCapture(); g_capturing = false; }
    }

    g_renderer.Render(state, static_cast<int>(g_lastWidth), static_cast<int>(g_lastHeight));
}

}  // namespace

// The input module (linux_input.cpp) reaches the shared block through these,
// mirroring the accessors dllmain.cpp provides on Windows.
SharedState* GetSharedState() { return g_block ? &g_block->state : nullptr; }
InputRing*   GetInputRing()   { return g_block ? &g_block->input : nullptr; }

}  // namespace overlay

// The interposer. Default visibility so the loader binds it ahead of libGL's.
extern "C" __attribute__((visibility("default")))
void glXSwapBuffers(Display* dpy, GLXDrawable drawable) {
    using Fn = void (*)(Display*, GLXDrawable);
    static Fn real = nullptr;
    if (!real) real = reinterpret_cast<Fn>(RealDlsym(RTLD_NEXT, "glXSwapBuffers"));

    overlay::OnSwap(dpy, drawable);   // composite into the back buffer first
    if (real) real(dpy, drawable);    // then present
}

// Some games (GLEW/GLAD-style loaders) resolve glXSwapBuffers through
// glXGetProcAddress rather than linking it directly, which would bypass the
// interposer above. Interpose the resolver too and hand back our own
// glXSwapBuffers for that name; everything else forwards to the real resolver.
namespace {
using GLFuncPtr = void (*)();
using GetProcFn = GLFuncPtr (*)(const GLubyte*);

// The real glXGetProcAddressARB, for extension entry points libGL doesn't export.
GLFuncPtr RealGetProc(const char* name) {
    static auto real = reinterpret_cast<GetProcFn>(RealDlsym(RTLD_NEXT, "glXGetProcAddressARB"));
    return real ? real(reinterpret_cast<const GLubyte*>(name)) : nullptr;
}
}  // namespace

// GLX windows, recorded so a present on one can be traced to its X window.
extern "C" __attribute__((visibility("default")))
GLXWindow glXCreateWindow(Display* dpy, GLXFBConfig config, Window win, const int* attribs) {
    using Fn = GLXWindow (*)(Display*, GLXFBConfig, Window, const int*);
    static auto real = reinterpret_cast<Fn>(RealDlsym(RTLD_NEXT, "glXCreateWindow"));
    GLXWindow glxWindow = real ? real(dpy, config, win, attribs) : 0;
    if (glxWindow) {
        std::lock_guard<std::mutex> lock(overlay::g_glxWindowsLock);
        overlay::g_glxWindows[glxWindow] = win;
    }
    return glxWindow;
}

extern "C" __attribute__((visibility("default")))
void glXDestroyWindow(Display* dpy, GLXWindow glxWindow) {
    using Fn = void (*)(Display*, GLXWindow);
    static auto real = reinterpret_cast<Fn>(RealDlsym(RTLD_NEXT, "glXDestroyWindow"));
    {
        std::lock_guard<std::mutex> lock(overlay::g_glxWindowsLock);
        overlay::g_glxWindows.erase(glxWindow);
    }
    if (real) real(dpy, glxWindow);
}

// GLX_OML_sync_control's present, which WINE uses instead of glXSwapBuffers when
// the driver has it (for swap intervals). Only reachable through
// glXGetProcAddress, which hands this one out below.
extern "C" __attribute__((visibility("default")))
int64_t glXSwapBuffersMscOML(Display* dpy, GLXDrawable drawable, int64_t target_msc,
                             int64_t divisor, int64_t remainder) {
    using Fn = int64_t (*)(Display*, GLXDrawable, int64_t, int64_t, int64_t);
    static auto real = reinterpret_cast<Fn>(RealGetProc("glXSwapBuffersMscOML"));

    overlay::OnSwap(dpy, drawable);
    return real ? real(dpy, drawable, target_msc, divisor, remainder) : 0;
}

namespace {
GLFuncPtr ResolveProc(const char* forwardSymbol, const GLubyte* name) {
    const char* n = reinterpret_cast<const char*>(name);
    if (n && std::strcmp(n, "glXSwapBuffers") == 0)
        return reinterpret_cast<GLFuncPtr>(&glXSwapBuffers);
    if (n && std::strcmp(n, "glXCreateWindow") == 0)
        return reinterpret_cast<GLFuncPtr>(&glXCreateWindow);
    if (n && std::strcmp(n, "glXDestroyWindow") == 0)
        return reinterpret_cast<GLFuncPtr>(&glXDestroyWindow);
    if (n && std::strcmp(n, "glXSwapBuffersMscOML") == 0)
        return RealGetProc(n) ? reinterpret_cast<GLFuncPtr>(&glXSwapBuffersMscOML) : nullptr;
    auto real = reinterpret_cast<GetProcFn>(RealDlsym(RTLD_NEXT, forwardSymbol));
    return real ? real(name) : nullptr;
}
}  // namespace

extern "C" __attribute__((visibility("default")))
GLFuncPtr glXGetProcAddressARB(const GLubyte* name) {
    return ResolveProc("glXGetProcAddressARB", name);
}

extern "C" __attribute__((visibility("default")))
GLFuncPtr glXGetProcAddress(const GLubyte* name) {
    return ResolveProc("glXGetProcAddress", name);
}

// --- EGL present path ------------------------------------------------------

extern "C" __attribute__((visibility("default")))
EGLBoolean eglSwapBuffers(EGLDisplay dpy, EGLSurface surface) {
    using Fn = EGLBoolean (*)(EGLDisplay, EGLSurface);
    static Fn real = nullptr;
    if (!real) real = reinterpret_cast<Fn>(RealDlsym(RTLD_NEXT, "eglSwapBuffers"));

    overlay::OnSwapEgl(dpy, surface);
    return real ? real(dpy, surface) : EGL_FALSE;
}

extern "C" __attribute__((visibility("default")))
EGLSurface eglCreateWindowSurface(EGLDisplay dpy, EGLConfig config,
                                  EGLNativeWindowType win, const EGLint* attribs) {
    using Fn = EGLSurface (*)(EGLDisplay, EGLConfig, EGLNativeWindowType, const EGLint*);
    static Fn real = nullptr;
    if (!real) real = reinterpret_cast<Fn>(RealDlsym(RTLD_NEXT, "eglCreateWindowSurface"));

    overlay::g_eglWindow = static_cast<uint64_t>(win);   // X11 Window for input capture
    return real ? real(dpy, config, win, attribs) : EGL_NO_SURFACE;
}

extern "C" __attribute__((visibility("default")))
__eglMustCastToProperFunctionPointerType eglGetProcAddress(const char* name) {
    if (name && std::strcmp(name, "eglSwapBuffers") == 0)
        return reinterpret_cast<__eglMustCastToProperFunctionPointerType>(&eglSwapBuffers);
    using Fn = __eglMustCastToProperFunctionPointerType (*)(const char*);
    static Fn real = nullptr;
    if (!real) real = reinterpret_cast<Fn>(RealDlsym(RTLD_NEXT, "eglGetProcAddress"));
    return real ? real(name) : nullptr;
}

// --- dlsym ---------------------------------------------------------------------
//
// Symbol interposition only catches calls the dynamic loader binds by name. WINE
// (winex11) instead dlopen()s libGL.so.1 and looks glXGetProcAddressARB up on that
// handle, then gets glXSwapBuffers / glXSwapBuffersMscOML through it, so none of
// the interposers above would ever run in a Proton or WINE game. Interposing dlsym
// closes that gap, as MangoHud and obs-vkcapture do: a lookup on a library handle
// (or RTLD_DEFAULT) of a function this payload hooks gets the hook instead.
//
// RTLD_NEXT lookups are never redirected: they come from other interposers
// (MangoHud, Steam's overlay...) wanting the definition after their own, and
// handing them ours would loop. They are answered as the C library would answer
// them for the caller, which forwarding them as-is would not do: the real dlsym
// takes "next" relative to its caller, which would then be this payload.

namespace {
bool InThisPayload(const void* address) {
    static const void* self = [] {
        Dl_info info{};
        return dladdr(reinterpret_cast<const void*>(&RealDlsymFn), &info) ? info.dli_fbase : nullptr;
    }();
    Dl_info info{};
    return self && dladdr(address, &info) && info.dli_fbase == self;
}

// The hook to return for a lookup of name, or null when this payload doesn't hook it.
void* HookFor(const char* name) {
    if (!name) return nullptr;
    if (std::strcmp(name, "glXSwapBuffers") == 0)       return reinterpret_cast<void*>(&glXSwapBuffers);
    if (std::strcmp(name, "glXCreateWindow") == 0)      return reinterpret_cast<void*>(&glXCreateWindow);
    if (std::strcmp(name, "glXDestroyWindow") == 0)     return reinterpret_cast<void*>(&glXDestroyWindow);
    if (std::strcmp(name, "glXGetProcAddressARB") == 0) return reinterpret_cast<void*>(&glXGetProcAddressARB);
    if (std::strcmp(name, "glXGetProcAddress") == 0)    return reinterpret_cast<void*>(&glXGetProcAddress);
    if (std::strcmp(name, "eglSwapBuffers") == 0)       return reinterpret_cast<void*>(&eglSwapBuffers);
    if (std::strcmp(name, "eglGetProcAddress") == 0)    return reinterpret_cast<void*>(&eglGetProcAddress);
    if (std::strcmp(name, "eglCreateWindowSurface") == 0) return reinterpret_cast<void*>(&eglCreateWindowSurface);
    return nullptr;
}

// RTLD_NEXT for a caller other than this payload: the first definition in an
// object loaded after the caller's, in load order.
void* NextAfter(const void* caller, const char* name) {
    Dl_info info{};
    struct link_map* callerMap = nullptr;
    if (!dladdr1(caller, &info, reinterpret_cast<void**>(&callerMap), RTLD_DL_LINKMAP) || !callerMap)
        return RealDlsym(RTLD_NEXT, name);   // can't tell who asked: best effort

    for (struct link_map* m = callerMap->l_next; m; m = m->l_next) {
        if (!m->l_name || !*m->l_name) continue;
        void* handle = dlopen(m->l_name, RTLD_LAZY | RTLD_NOLOAD);
        if (!handle) continue;   // e.g. the vDSO
        void* symbol = RealDlsym(handle, name);   // searches m, then its dependencies
        dlclose(handle);
        if (!symbol) continue;

        // Only take it if it is defined in m or after it, never before the caller.
        struct link_map* defining = nullptr;
        Dl_info symbolInfo{};
        if (!dladdr1(symbol, &symbolInfo, reinterpret_cast<void**>(&defining), RTLD_DL_LINKMAP) || !defining)
            return symbol;
        for (struct link_map* after = m; after; after = after->l_next)
            if (after == defining) return symbol;
    }
    return nullptr;
}
}  // namespace

extern "C" __attribute__((visibility("default")))
void* dlsym(void* handle, const char* name) {
    const void* caller = __builtin_return_address(0);

    if (handle == RTLD_NEXT)
        return InThisPayload(caller) ? RealDlsym(RTLD_NEXT, name) : NextAfter(caller, name);

    // Never hand this payload its own hooks: it looks things up to reach the real ones.
    if (!InThisPayload(caller))
        if (void* hook = HookFor(name))
            if (RealDlsym(handle, name))   // only where the real one exists (e.g. libGL, not libc)
                return hook;

    return RealDlsym(handle, name);
}
