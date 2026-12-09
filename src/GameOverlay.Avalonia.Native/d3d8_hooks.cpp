// Direct3D 8 present hooks.
//
// D3D8, like D3D9, has no DXGI and no global present entry point, so the device
// vtable can only be reached through a live device. The obvious route - create a
// throwaway probe device and read its vtable - fails for the games that matter:
// a D3D8 title that owns the display in exclusive fullscreen makes a second
// CreateDevice return D3DERR_DEVICELOST, so the probe never gets a device.
//
// Instead we intercept the game's own device creation. IDirect3D8::CreateDevice
// lives in d3d8.dll and is shared by every IDirect3D8, so patching it once (its
// address read from a factory-only Direct3DCreate8, which never touches the
// adapter) catches the game's call. In that detour we read EndScene and Reset
// from the real device the game just created and hook those. We hook EndScene
// (where the game is mid-scene and the backbuffer is the current target, so the
// overlay can be drawn) and Reset (to drop our D3DPOOL_DEFAULT texture before
// the device is reset).
//
// Direct3DCreate8 is resolved with GetProcAddress rather than an import, so this
// translation unit never forces d3d8.dll to load into a game that does not use
// it - the same rule the D3D9 and OpenGL hooks follow.
//
// d3d8.h was removed from the modern Windows SDK, so the headers are vendored
// under third_party/d3d8.

#include "d3d8_hooks.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "third_party/d3d8/d3d8.h"
#include <MinHook.h>

#include "d3d8_renderer.h"
#include "hooks.h"
#include "input.h"
#include "log.h"
#include "shared_state.h"

namespace overlay {
namespace {

// IDirect3DDevice8 vtable slots. Fixed by COM binary compatibility, so
// hardcoding them is safe - the same values every D3D8 tool has relied on.
//   14 Reset
//   15 Present
//   35 EndScene
constexpr int kSlotReset = 14;
constexpr int kSlotEndScene = 35;

// IDirect3D8 (the factory) vtable slot for CreateDevice. D3D8 has one fewer
// method than D3D9 here (no CheckDeviceFormatConversion), so this is 15, not 16.
constexpr int kSlotCreateDevice = 15;

using EndSceneFn = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice8*);
using ResetFn = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice8*, D3DPRESENT_PARAMETERS*);
using CreateDeviceFn = HRESULT(STDMETHODCALLTYPE*)(IDirect3D8*, UINT, D3DDEVTYPE, HWND, DWORD,
                                                   D3DPRESENT_PARAMETERS*, IDirect3DDevice8**);
using Direct3DCreate8Fn = IDirect3D8*(WINAPI*)(UINT);

EndSceneFn     g_originalEndScene = nullptr;
ResetFn        g_originalReset = nullptr;
CreateDeviceFn g_originalCreateDevice = nullptr;

D3D8Renderer g_renderer8;
bool         g_installed = false;          // EndScene/Reset present hooks live
bool         g_createDeviceHooked = false; // IDirect3D8::CreateDevice hook armed
bool         g_deviceHooked = false;       // present hooks captured from a device
bool         g_published = false;
thread_local bool tls_inEndScene = false;

// Reads the backbuffer size and the device window. D3D8 has no GetSwapChain
// accessor (unlike D3D9), so the size comes straight from the current
// backbuffer surface and the window from the creation parameters.
void ResolveWindowAndSize(IDirect3DDevice8* device, HWND& hwnd, uint32_t& width, uint32_t& height) {
    hwnd = nullptr;
    width = height = 0;

    IDirect3DSurface8* backBuffer = nullptr;
    if (SUCCEEDED(device->GetBackBuffer(0, D3DBACKBUFFER_TYPE_MONO, &backBuffer)) && backBuffer) {
        D3DSURFACE_DESC desc{};
        if (SUCCEEDED(backBuffer->GetDesc(&desc))) {
            width = desc.Width;
            height = desc.Height;
        }
        backBuffer->Release();
    }

    D3DDEVICE_CREATION_PARAMETERS cp{};
    if (SUCCEEDED(device->GetCreationParameters(&cp))) hwnd = cp.hFocusWindow;
}

void PublishSize(IDirect3DDevice8* device, SharedState* state, bool first) {
    HWND hwnd = nullptr;
    uint32_t width = 0, height = 0;
    ResolveWindowAndSize(device, hwnd, width, height);
    if (width == 0 || height == 0) return;

    if (first) {
        state->graphicsApi = kGraphicsApiD3D8;
        // LUID stays 0: the CPU transport shares no GPU resource, so there is no
        // adapter to match against - the payload uploads on the game's own device.
        state->gameHwnd = reinterpret_cast<uint64_t>(hwnd);
        state->gameWidth = width;
        state->gameHeight = height;
        if (hwnd) InstallInputHook(hwnd);
        InterlockedIncrement(reinterpret_cast<volatile LONG*>(&state->swapchainGeneration));
        OVERLAY_LOG("D3D8 present detected (hwnd 0x%llX, %ux%u)",
                    static_cast<unsigned long long>(state->gameHwnd), width, height);
        return;
    }

    if (width != state->gameWidth || height != state->gameHeight) {
        state->gameWidth = width;
        state->gameHeight = height;
        InterlockedIncrement(reinterpret_cast<volatile LONG*>(&state->swapchainGeneration));
    }
}

HRESULT STDMETHODCALLTYPE EndSceneDetour(IDirect3DDevice8* device) {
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
                g_renderer8.Render(device, state);
            } else if (state->inputCapture) {
                ForceReleaseCapture();
            }
        }

        tls_inEndScene = false;
    }
    return g_originalEndScene(device);
}

HRESULT STDMETHODCALLTYPE ResetDetour(IDirect3DDevice8* device, D3DPRESENT_PARAMETERS* params) {
    // The DEFAULT-pool texture must be gone before Reset, or Reset fails outright.
    g_renderer8.OnDeviceLost();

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
void InstallPresentHooksFromDevice(IDirect3DDevice8* device) {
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
        OVERLAY_LOG("D3D8 present hooks installed (EndScene, Reset)");
    } else {
        OVERLAY_LOG("failed to hook D3D8 EndScene/Reset");
    }
}

// Intercepts the game's own IDirect3D8::CreateDevice. The real device it returns
// carries the vtable we need; reading EndScene/Reset from it avoids ever
// creating a competing device.
HRESULT STDMETHODCALLTYPE CreateDeviceDetour(IDirect3D8* self, UINT adapter, D3DDEVTYPE type,
                                             HWND focusWindow, DWORD behavior,
                                             D3DPRESENT_PARAMETERS* params,
                                             IDirect3DDevice8** returnedDevice) {
    HRESULT hr = g_originalCreateDevice(self, adapter, type, focusWindow, behavior,
                                        params, returnedDevice);
    if (SUCCEEDED(hr) && returnedDevice && *returnedDevice)
        InstallPresentHooksFromDevice(*returnedDevice);
    return hr;
}

// Late attach: the game created its device before we arrived, so the
// CreateDevice hook will never see it. Create a throwaway device of our own
// instead; it goes through the hooked CreateDevice, which reads EndScene and
// Reset from it (the slots are shared by every HAL device). This can fail while
// the game holds exclusive fullscreen (D3DERR_DEVICELOST), which is why it is
// only the late-attach fallback.
void ProbeForPresentHooks(IDirect3D8* d3d) {
    WNDCLASSEXW wc{ sizeof(wc) };
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"AvaloniaOverlayD3D8Probe";
    RegisterClassExW(&wc);

    // A real, non-degenerate window: deriving a backbuffer from a 1x1 client
    // area can make CreateDevice fail. The window is never shown.
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"", WS_OVERLAPPEDWINDOW, 0, 0, 256, 256,
                                nullptr, nullptr, wc.hInstance, nullptr);
    if (!hwnd) {
        OVERLAY_LOG("D3D8 probe window creation failed: %lu", GetLastError());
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

    IDirect3DDevice8* device = nullptr;
    HRESULT hr = d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, hwnd, behavior, &pp,
                                   &device);
    if (hr == D3DERR_INVALIDCALL) {
        // D3D8 is stricter than D3D9 about a windowed backbuffer: it can refuse
        // UNKNOWN and want the adapter's current format, which a fullscreen game
        // may have switched to 16-bit.
        D3DDISPLAYMODE mode{};
        if (SUCCEEDED(d3d->GetAdapterDisplayMode(D3DADAPTER_DEFAULT, &mode))) {
            pp.BackBufferFormat = mode.Format;
            hr = d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, hwnd, behavior, &pp,
                                   &device);
        }
    }
    if (FAILED(hr) || !device) {
        // The reference rasterizer, purely to read the vtable: d3d8.dll uses the
        // same device class for both, and REF does not compete for the adapter
        // the game holds in exclusive fullscreen.
        hr = d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_REF, hwnd, behavior, &pp, &device);
    }
    if (SUCCEEDED(hr) && device) {
        device->Release();
        OVERLAY_LOG("D3D8 late attach: present hooks taken from a probe device");
    } else {
        OVERLAY_LOG("D3D8 late attach: probe device creation failed: 0x%08lX",
                    static_cast<unsigned long>(hr));
    }
    DestroyWindow(hwnd);
}

} // namespace

bool InstallD3D8Hooks(bool mayBeRunning) {
    if (g_createDeviceHooked) return true;

    HMODULE d3d8 = GetModuleHandleW(L"d3d8.dll");
    if (!d3d8) return false;   // not a D3D8 game yet; the LoadLibrary hook retries

    auto create = reinterpret_cast<Direct3DCreate8Fn>(GetProcAddress(d3d8, "Direct3DCreate8"));
    if (!create) return false;

    // Direct3DCreate8 only allocates the IDirect3D8 factory; unlike CreateDevice
    // it never touches the adapter, so it is safe even while the game owns the
    // display in exclusive fullscreen. We use it purely to read the shared
    // CreateDevice slot, then release it.
    IDirect3D8* d3d = create(D3D_SDK_VERSION);
    if (!d3d) {
        OVERLAY_LOG("Direct3DCreate8 returned null");
        return false;
    }

    void** vtable = *reinterpret_cast<void***>(d3d);
    void* createDevice = vtable[kSlotCreateDevice];

    bool ok = MH_CreateHook(createDevice, reinterpret_cast<void*>(&CreateDeviceDetour),
                            reinterpret_cast<void**>(&g_originalCreateDevice)) == MH_OK;
    if (ok) ok = MH_EnableHook(createDevice) == MH_OK;

    if (!ok) {
        d3d->Release();
        OVERLAY_LOG("failed to hook IDirect3D8::CreateDevice");
        return false;
    }

    g_createDeviceHooked = true;
    if (mayBeRunning) {
        ProbeForPresentHooks(d3d);
    } else {
        OVERLAY_LOG("D3D8 CreateDevice hook armed; waiting for the game to create its device");
    }
    d3d->Release();
    return true;
}

void RemoveD3D8Hooks() {
    if (!g_installed && !g_createDeviceHooked) return;
    g_renderer8.Shutdown();
    g_installed = false;
    g_createDeviceHooked = false;
    g_deviceHooked = false;
    g_published = false;
}

} // namespace overlay
