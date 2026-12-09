// Direct3D 9 present hooks.
//
// D3D9, like D3D8, has no DXGI and no global present entry point, so the device
// vtable can only be reached through a live device. Creating a throwaway probe
// device to read its vtable works for windowed games but fails for a title that
// owns the display in exclusive fullscreen: a second CreateDevice returns
// D3DERR_DEVICELOST, so the probe never gets a device.
//
// Instead we intercept the game's own device creation. IDirect3D9::CreateDevice
// lives in d3d9.dll and is shared by every IDirect3D9, so patching it once (its
// address read from a factory-only Direct3DCreate9, which never touches the
// adapter) catches the game's call. In that detour we read EndScene and Reset
// from the real device the game just created and hook those. We hook EndScene
// (where the game is mid-scene and the backbuffer is the current target, so the
// overlay can be drawn) and Reset (to drop our D3DPOOL_DEFAULT texture before
// the device is reset).
//
// Direct3DCreate9 is resolved with GetProcAddress rather than an import, so this
// translation unit never forces d3d9.dll to load into a game that does not use
// it - the same rule the OpenGL hooks follow for opengl32.

#include "d3d9_hooks.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d9.h>
#include <MinHook.h>

#include "d3d9_renderer.h"
#include "hooks.h"
#include "input.h"
#include "log.h"
#include "shared_state.h"

namespace overlay {
namespace {

// IDirect3DDevice9 vtable slots. Fixed by COM binary compatibility, so hardcoding
// them is safe - the same values every D3D9 overlay has relied on for 20 years.
//   16 Reset
//   17 Present
//   42 EndScene
constexpr int kSlotReset = 16;
constexpr int kSlotEndScene = 42;

// IDirect3D9 (the factory) vtable slot for CreateDevice. D3D9 has one more method
// than D3D8 here (CheckDeviceFormatConversion), so this is 16, not 15.
// IDirect3D9Ex adds GetAdapterModeCountEx 17, EnumAdapterModesEx 18,
// GetAdapterDisplayModeEx 19, CreateDeviceEx 20.
constexpr int kSlotCreateDevice = 16;
constexpr int kSlotCreateDeviceEx = 20;

using EndSceneFn = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*);
using ResetFn = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRESENT_PARAMETERS*);
using CreateDeviceFn = HRESULT(STDMETHODCALLTYPE*)(IDirect3D9*, UINT, D3DDEVTYPE, HWND, DWORD,
                                                   D3DPRESENT_PARAMETERS*, IDirect3DDevice9**);
using CreateDeviceExFn = HRESULT(STDMETHODCALLTYPE*)(IDirect3D9Ex*, UINT, D3DDEVTYPE, HWND, DWORD,
                                                     D3DPRESENT_PARAMETERS*, D3DDISPLAYMODEEX*,
                                                     IDirect3DDevice9Ex**);
using Direct3DCreate9Fn = IDirect3D9*(WINAPI*)(UINT);
using Direct3DCreate9ExFn = HRESULT(WINAPI*)(UINT, IDirect3D9Ex**);

EndSceneFn          g_originalEndScene = nullptr;
ResetFn             g_originalReset = nullptr;
CreateDeviceFn      g_originalCreateDevice = nullptr;
CreateDeviceExFn    g_originalCreateDeviceEx = nullptr;
Direct3DCreate9Fn   g_originalDirect3DCreate9 = nullptr;
Direct3DCreate9ExFn g_originalDirect3DCreate9Ex = nullptr;
void*               g_hookedCreateDevice = nullptr;     // target address actually patched
void*               g_hookedCreateDeviceEx = nullptr;
SRWLOCK             g_factoryHookLock = SRWLOCK_INIT;

D3D9Renderer g_renderer9;
bool         g_installed = false;          // EndScene/Reset present hooks live
bool         g_createDeviceHooked = false; // IDirect3D9::CreateDevice hook armed
bool         g_deviceHooked = false;       // present hooks captured from a device
bool         g_published = false;
thread_local bool tls_inEndScene = false;

// Reads the swapchain's window and backbuffer size. hDeviceWindow can be null on
// a device created with only a focus window, so fall back to that.
void ResolveWindowAndSize(IDirect3DDevice9* device, HWND& hwnd, uint32_t& width, uint32_t& height) {
    hwnd = nullptr;
    width = height = 0;

    IDirect3DSwapChain9* swapChain = nullptr;
    if (SUCCEEDED(device->GetSwapChain(0, &swapChain)) && swapChain) {
        D3DPRESENT_PARAMETERS pp{};
        if (SUCCEEDED(swapChain->GetPresentParameters(&pp))) {
            hwnd = pp.hDeviceWindow;
            width = pp.BackBufferWidth;
            height = pp.BackBufferHeight;
        }
        swapChain->Release();
    }

    if (!hwnd) {
        D3DDEVICE_CREATION_PARAMETERS cp{};
        if (SUCCEEDED(device->GetCreationParameters(&cp))) hwnd = cp.hFocusWindow;
    }
}

void PublishSize(IDirect3DDevice9* device, SharedState* state, bool first) {
    HWND hwnd = nullptr;
    uint32_t width = 0, height = 0;
    ResolveWindowAndSize(device, hwnd, width, height);
    if (width == 0 || height == 0) return;

    if (first) {
        state->graphicsApi = kGraphicsApiD3D9;
        // LUID stays 0: the CPU transport shares no GPU resource, so there is no
        // adapter to match against - the payload uploads on the game's own device.
        state->gameHwnd = reinterpret_cast<uint64_t>(hwnd);
        state->gameWidth = width;
        state->gameHeight = height;
        if (hwnd) InstallInputHook(hwnd);
        InterlockedIncrement(reinterpret_cast<volatile LONG*>(&state->swapchainGeneration));
        OVERLAY_LOG("D3D9 present detected (hwnd 0x%llX, %ux%u)",
                    static_cast<unsigned long long>(state->gameHwnd), width, height);
        return;
    }

    if (width != state->gameWidth || height != state->gameHeight) {
        state->gameWidth = width;
        state->gameHeight = height;
        InterlockedIncrement(reinterpret_cast<volatile LONG*>(&state->swapchainGeneration));
    }
}

HRESULT STDMETHODCALLTYPE EndSceneDetour(IDirect3DDevice9* device) {
    if (!tls_inEndScene) {
        tls_inEndScene = true;

        if (SharedState* state = GetSharedState()) {
            InterlockedIncrement(reinterpret_cast<volatile LONG*>(&state->presentCount));

            if (!g_published) {
                g_published = true;
                PublishSize(device, state, /*first=*/true);
            } else {
                PublishSize(device, state, /*first=*/false);
            }

            if (HostIsAlive(state)) {
                g_renderer9.Render(device, state);
            } else if (state->inputCapture) {
                ForceReleaseCapture();
            }
        }

        tls_inEndScene = false;
    }
    return g_originalEndScene(device);
}

HRESULT STDMETHODCALLTYPE ResetDetour(IDirect3DDevice9* device, D3DPRESENT_PARAMETERS* params) {
    // The DEFAULT-pool texture must be gone before Reset, or Reset fails outright.
    g_renderer9.OnDeviceLost();

    HRESULT hr = g_originalReset(device, params);

    if (SUCCEEDED(hr)) {
        if (SharedState* state = GetSharedState()) {
            PublishSize(device, state, /*first=*/false);
        }
    }
    return hr;
}

// Installs the EndScene/Reset present hooks by reading their slots from a real
// device the game just created. This never creates a device of its own, which
// is what lets it work when the game holds the adapter in exclusive fullscreen
// (a second CreateDevice would fail with D3DERR_DEVICELOST).
void InstallPresentHooksFromDevice(IDirect3DDevice9* device) {
    if (g_deviceHooked || !device) return;
    g_deviceHooked = true;

    void** vtable = *reinterpret_cast<void***>(device);
    void* endScene = vtable[kSlotEndScene];
    void* reset = vtable[kSlotReset];

    bool ok = MH_CreateHook(endScene, reinterpret_cast<void*>(&EndSceneDetour),
                            reinterpret_cast<void**>(&g_originalEndScene)) == MH_OK;
    ok &= MH_CreateHook(reset, reinterpret_cast<void*>(&ResetDetour),
                        reinterpret_cast<void**>(&g_originalReset)) == MH_OK;
    if (ok) {
        ok &= MH_EnableHook(endScene) == MH_OK;
        ok &= MH_EnableHook(reset) == MH_OK;
    }

    if (ok) {
        g_installed = true;
        OVERLAY_LOG("D3D9 present hooks installed (EndScene, Reset)");
    } else {
        OVERLAY_LOG("failed to hook D3D9 EndScene/Reset");
    }
}

// Intercepts the game's own IDirect3D9::CreateDevice. The real device it returns
// carries the vtable we need; reading EndScene/Reset from it avoids ever
// creating a competing device.
HRESULT STDMETHODCALLTYPE CreateDeviceDetour(IDirect3D9* self, UINT adapter, D3DDEVTYPE type,
                                             HWND focusWindow, DWORD behavior,
                                             D3DPRESENT_PARAMETERS* params,
                                             IDirect3DDevice9** returnedDevice) {
    HRESULT hr = g_originalCreateDevice(self, adapter, type, focusWindow, behavior,
                                        params, returnedDevice);
    if (SUCCEEDED(hr) && returnedDevice && *returnedDevice)
        InstallPresentHooksFromDevice(*returnedDevice);
    return hr;
}

// Direct3DCreate9Ex games create their device through CreateDeviceEx, a separate
// function from CreateDevice.
HRESULT STDMETHODCALLTYPE CreateDeviceExDetour(IDirect3D9Ex* self, UINT adapter, D3DDEVTYPE type,
                                               HWND focusWindow, DWORD behavior,
                                               D3DPRESENT_PARAMETERS* params,
                                               D3DDISPLAYMODEEX* fullscreenMode,
                                               IDirect3DDevice9Ex** returnedDevice) {
    HRESULT hr = g_originalCreateDeviceEx(self, adapter, type, focusWindow, behavior, params,
                                          fullscreenMode, returnedDevice);
    if (SUCCEEDED(hr) && returnedDevice && *returnedDevice)
        InstallPresentHooksFromDevice(*returnedDevice);
    return hr;
}

// Hooks CreateDevice (and CreateDeviceEx, for an IDirect3D9Ex) on the vtable of
// the factory given. Hooks only once per function: the first factory seen
// supplies it, and a later factory is only checked for a different address.
void HookFactory(IDirect3D9* d3d, bool isEx, const char* source) {
    void** vtable = *reinterpret_cast<void***>(d3d);

    AcquireSRWLockExclusive(&g_factoryHookLock);
    void* createDevice = vtable[kSlotCreateDevice];
    if (!g_hookedCreateDevice) {
        if (MH_CreateHook(createDevice, reinterpret_cast<void*>(&CreateDeviceDetour),
                          reinterpret_cast<void**>(&g_originalCreateDevice)) == MH_OK &&
            MH_EnableHook(createDevice) == MH_OK) {
            g_hookedCreateDevice = createDevice;
            OVERLAY_LOG("D3D9 CreateDevice hooked at %p (factory from %s)", createDevice, source);
        } else {
            OVERLAY_LOG("failed to hook IDirect3D9::CreateDevice at %p", createDevice);
        }
    } else if (createDevice != g_hookedCreateDevice) {
        OVERLAY_LOG_ONCE("D3D9 factory from %s has a different CreateDevice (%p, hooked %p)",
                         source, createDevice, g_hookedCreateDevice);
    }

    if (isEx) {
        void* createDeviceEx = vtable[kSlotCreateDeviceEx];
        if (!g_hookedCreateDeviceEx &&
            MH_CreateHook(createDeviceEx, reinterpret_cast<void*>(&CreateDeviceExDetour),
                          reinterpret_cast<void**>(&g_originalCreateDeviceEx)) == MH_OK &&
            MH_EnableHook(createDeviceEx) == MH_OK) {
            g_hookedCreateDeviceEx = createDeviceEx;
            OVERLAY_LOG("D3D9 CreateDeviceEx hooked at %p (factory from %s)", createDeviceEx, source);
        }
    }
    ReleaseSRWLockExclusive(&g_factoryHookLock);
}

// The game's own factory. Hooking it here, rather than only from a factory the
// payload creates itself, is what catches the game's device: a factory created
// while the process is still starting (the suspended launch) has been seen not to
// share its CreateDevice with the one the game gets.
IDirect3D9* WINAPI Direct3DCreate9Detour(UINT sdkVersion) {
    IDirect3D9* d3d = g_originalDirect3DCreate9(sdkVersion);
    if (d3d) HookFactory(d3d, false, "Direct3DCreate9");
    return d3d;
}

HRESULT WINAPI Direct3DCreate9ExDetour(UINT sdkVersion, IDirect3D9Ex** d3d) {
    HRESULT hr = g_originalDirect3DCreate9Ex(sdkVersion, d3d);
    if (SUCCEEDED(hr) && d3d && *d3d) HookFactory(*d3d, true, "Direct3DCreate9Ex");
    return hr;
}

// Late attach: the game created its device before we arrived, so the
// CreateDevice hook will never see it. Create a throwaway device of our own
// instead; it goes through the hooked CreateDevice, which reads EndScene and
// Reset from it (the slots are shared by every HAL device). This can fail while
// the game holds exclusive fullscreen (D3DERR_DEVICELOST), which is why it is
// only the late-attach fallback.
void ProbeForPresentHooks(IDirect3D9* d3d) {
    WNDCLASSEXW wc{ sizeof(wc) };
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"AvaloniaOverlayD3D9Probe";
    RegisterClassExW(&wc);

    // A real, non-degenerate window: deriving a backbuffer from a 1x1 client
    // area can make CreateDevice fail. The window is never shown.
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"", WS_OVERLAPPEDWINDOW, 0, 0, 256, 256,
                                nullptr, nullptr, wc.hInstance, nullptr);
    if (!hwnd) {
        OVERLAY_LOG("D3D9 probe window creation failed: %lu", GetLastError());
        return;
    }

    // MULTITHREADED: the game is rendering on its own thread meanwhile.
    D3DPRESENT_PARAMETERS pp{};
    pp.Windowed = TRUE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.BackBufferFormat = D3DFMT_UNKNOWN;
    pp.hDeviceWindow = hwnd;
    const DWORD behavior = D3DCREATE_SOFTWARE_VERTEXPROCESSING | D3DCREATE_MULTITHREADED |
                           D3DCREATE_FPU_PRESERVE;

    IDirect3DDevice9* device = nullptr;
    HRESULT hr = d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, hwnd, behavior, &pp,
                                   &device);
    if (FAILED(hr) || !device) {
        // The reference rasterizer, purely to read the vtable: d3d9.dll uses the
        // same device class for both, and REF does not compete for the adapter
        // the game holds in exclusive fullscreen.
        hr = d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_REF, hwnd, behavior, &pp, &device);
    }
    if ((FAILED(hr) || !device) && g_originalDirect3DCreate9Ex) {
        // While a game holds exclusive fullscreen every plain D3D9 device, REF
        // included, is refused with D3DERR_DEVICELOST. D3D9Ex devices are exempt
        // from that kind of device loss, and d3d9.dll implements both with the
        // same device class, so an Ex device carries the same EndScene and Reset.
        IDirect3D9Ex* d3dEx = nullptr;
        if (SUCCEEDED(g_originalDirect3DCreate9Ex(D3D_SDK_VERSION, &d3dEx)) && d3dEx) {
            IDirect3DDevice9Ex* deviceEx = nullptr;
            hr = d3dEx->CreateDeviceEx(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, hwnd, behavior, &pp,
                                       nullptr, &deviceEx);
            if (SUCCEEDED(hr) && deviceEx) device = deviceEx;
            d3dEx->Release();
        }
    }
    if (SUCCEEDED(hr) && device) {
        // Normally the hooked CreateDevice has already done this; the Ex probe
        // and a factory whose CreateDevice is not the hooked one rely on it.
        InstallPresentHooksFromDevice(device);
        device->Release();
        OVERLAY_LOG("D3D9 late attach: present hooks taken from a probe device");
    } else {
        OVERLAY_LOG("D3D9 late attach: probe device creation failed: 0x%08lX",
                    static_cast<unsigned long>(hr));
    }
    DestroyWindow(hwnd);
}

} // namespace

bool InstallD3D9Hooks(bool mayBeRunning) {
    if (g_createDeviceHooked) return true;

    HMODULE d3d9 = GetModuleHandleW(L"d3d9.dll");
    if (!d3d9) return false;   // not a D3D9 game yet; the LoadLibrary hook retries

    auto create = reinterpret_cast<Direct3DCreate9Fn>(GetProcAddress(d3d9, "Direct3DCreate9"));
    if (!create) return false;
    auto createEx = reinterpret_cast<Direct3DCreate9ExFn>(GetProcAddress(d3d9, "Direct3DCreate9Ex"));

    // The exports first, so every factory the game creates from here on gets
    // its CreateDevice hooked.
    bool ok = MH_CreateHook(reinterpret_cast<void*>(create),
                            reinterpret_cast<void*>(&Direct3DCreate9Detour),
                            reinterpret_cast<void**>(&g_originalDirect3DCreate9)) == MH_OK &&
              MH_EnableHook(reinterpret_cast<void*>(create)) == MH_OK;
    if (createEx &&
        MH_CreateHook(reinterpret_cast<void*>(createEx),
                      reinterpret_cast<void*>(&Direct3DCreate9ExDetour),
                      reinterpret_cast<void**>(&g_originalDirect3DCreate9Ex)) == MH_OK) {
        MH_EnableHook(reinterpret_cast<void*>(createEx));
    }
    if (!ok) {
        OVERLAY_LOG("failed to hook Direct3DCreate9");
        return false;
    }

    // Then a factory of our own, for a game that created its factory before
    // the payload arrived (late attach). Direct3DCreate9 only allocates the
    // factory; unlike CreateDevice it never touches the adapter, so it is safe
    // even while the game owns the display in exclusive fullscreen.
    g_createDeviceHooked = true;
    if (IDirect3D9* d3d = g_originalDirect3DCreate9(D3D_SDK_VERSION)) {
        HookFactory(d3d, false, "the payload");
        if (mayBeRunning) ProbeForPresentHooks(d3d);
        d3d->Release();
    }

    if (!mayBeRunning) OVERLAY_LOG("D3D9 hooks armed; waiting for the game to create its device");
    return true;
}

void RemoveD3D9Hooks() {
    if (!g_installed && !g_createDeviceHooked) return;
    g_renderer9.Shutdown();
    g_installed = false;
    g_createDeviceHooked = false;
    g_deviceHooked = false;
    g_published = false;
    g_hookedCreateDevice = nullptr;
    g_hookedCreateDeviceEx = nullptr;
}

} // namespace overlay
