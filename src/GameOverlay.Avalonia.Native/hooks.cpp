#include "hooks.h"

#include <d3d10_1.h>
#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <MinHook.h>

#include "d3d8_hooks.h"
#include "d3d9_hooks.h"
#include "d3d10_renderer.h"
#include "d3d11_renderer.h"
#include "d3d12_renderer.h"
#include "input.h"
#include "log.h"
#include "opengl_hooks.h"
#include "shared_state.h"
#include "vulkan_hooks.h"

#pragma comment(lib, "d3d10.lib")
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")

namespace overlay {
namespace {

// Vtable slots on the DXGI swapchain interfaces. These are fixed by COM
// binary compatibility and cannot change without breaking every shipped
// D3D application, so hardcoding them is safe.
//
//   IUnknown              0..2   QueryInterface / AddRef / Release
//   IDXGIObject           3..6   Set/GetPrivateData, SetPrivateDataInterface, GetParent
//   IDXGIDeviceSubObject  7      GetDevice
//   IDXGISwapChain        8..17  Present, GetBuffer, Set/GetFullscreenState, GetDesc,
//                                ResizeBuffers, ResizeTarget, GetContainingOutput, ...
//   IDXGISwapChain1       18..28 GetDesc1, GetFullscreenDesc, GetHwnd, GetCoreWindow,
//                                Present1, ...
constexpr int kSlotPresent = 8;
constexpr int kSlotResizeBuffers = 13;
constexpr int kSlotPresent1 = 22;

// ID3D12CommandQueue vtable:
//   IUnknown            0..2
//   ID3D12Object        3..6   Get/SetPrivateData, SetPrivateDataInterface, SetName
//   ID3D12DeviceChild   7      GetDevice
//   ID3D12Pageable      -      (adds nothing)
//   ID3D12CommandQueue  8..    UpdateTileMappings, CopyTileMappings,
//                              ExecuteCommandLists, ...
constexpr int kSlotExecuteCommandLists = 10;

using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using Present1Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT,
                                               const DXGI_PRESENT_PARAMETERS*);
using ResizeBuffersFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT,
                                                    DXGI_FORMAT, UINT);

PresentFn       g_originalPresent = nullptr;
Present1Fn      g_originalPresent1 = nullptr;
ResizeBuffersFn g_originalResizeBuffers = nullptr;

using ExecuteCommandListsFn = void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT,
                                                      ID3D12CommandList* const*);
ExecuteCommandListsFn g_originalExecuteCommandLists = nullptr;

D3D10Renderer g_renderer10;
D3D11Renderer g_renderer;
D3D12Renderer g_renderer12;
bool          g_hooksInstalled = false;

// Which API the swapchain belongs to. Resolved once, on the first Present.
enum class GraphicsApi { Unknown, D3D10, D3D11, D3D12, Unsupported };
GraphicsApi g_api = GraphicsApi::Unknown;

// The game device's DIRECT queues, caught in flight by the ExecuteCommandLists
// hook, for a swapchain created before the payload arrived. Engines keep more
// than one DIRECT queue (Unreal does), and only the one the swapchain was
// created on is safe to draw on, so they are candidates, not answers:
// FindReferencedQueue picks the one the swapchain object points at.
//
// Lock-free: slots fill once and are then read-only until RemoveHooks. Each
// holds a reference so a candidate cannot be freed and its address reused.
constexpr int kQueueCandidateSlots = 8;
ID3D12CommandQueue* volatile g_queueCandidates[kQueueCandidateSlots] = {};
// Queues already looked at and rejected (another type or device). Identity
// only, so the hot path skips them without calling into D3D12 again.
constexpr int kQueueRejectedSlots = 16;
void* volatile               g_queueRejected[kQueueRejectedSlots] = {};
// Set once a swapchain's queue is known; the hook stops looking.
volatile LONG                g_queueResolved = 0;
LONG                         g_queueHookRequested = 0;
// IUnknown of the swapchain's D3D12 device, so the hook only captures that
// device's queues. Other devices in the process (frame generation, capture
// tools, launch overlays) submit on DIRECT queues too.
IUnknown* volatile          g_gameDevice12 = nullptr;

// Guards against re-entering our own compositing path when a driver or a
// wrapping layer re-enters Present on the same thread.
thread_local bool tls_inPresent = false;

// Serializes the compositing path across threads. Games and the layers they
// load (Streamline, frame generation) present from more than one thread, and
// the API classification and renderers are not thread-safe. A thread that finds
// it held skips the overlay for that Present rather than waiting.
SRWLOCK g_presentLock = SRWLOCK_INIT;

// --- D3D12 swapchain -> queue -----------------------------------------------
//
// A D3D12 swapchain is created on a command queue, and only work submitted on
// that queue is ordered against its Present. DXGI does not expose it afterwards,
// so the factory's CreateSwapChain* calls are hooked and the queue recorded per
// swapchain. The ExecuteCommandLists capture stays as the fallback for a
// swapchain created before the payload arrived (late attach).

// IDXGIFactory vtable:
//   IUnknown 0..2, IDXGIObject 3..6,
//   IDXGIFactory   7..11  EnumAdapters, MakeWindowAssociation, GetWindowAssociation,
//                         CreateSwapChain, CreateSoftwareAdapter
//   IDXGIFactory1 12..13  EnumAdapters1, IsCurrent
//   IDXGIFactory2 14..24  IsWindowedStereoEnabled, CreateSwapChainForHwnd,
//                         CreateSwapChainForCoreWindow, GetSharedResourceAdapterLuid,
//                         Register/Unregister stereo and occlusion status (18..23),
//                         CreateSwapChainForComposition
constexpr int kSlotCreateSwapChain = 10;
constexpr int kSlotCreateSwapChainForHwnd = 15;
constexpr int kSlotCreateSwapChainForCoreWindow = 16;
constexpr int kSlotCreateSwapChainForComposition = 24;

using CreateSwapChainFn = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory*, IUnknown*,
                                                      DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);
using CreateSwapChainForHwndFn = HRESULT(STDMETHODCALLTYPE*)(
    IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*,
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**);
using CreateSwapChainForCoreWindowFn = HRESULT(STDMETHODCALLTYPE*)(
    IDXGIFactory2*, IUnknown*, IUnknown*, const DXGI_SWAP_CHAIN_DESC1*, IDXGIOutput*,
    IDXGISwapChain1**);
using CreateSwapChainForCompositionFn = HRESULT(STDMETHODCALLTYPE*)(
    IDXGIFactory2*, IUnknown*, const DXGI_SWAP_CHAIN_DESC1*, IDXGIOutput*, IDXGISwapChain1**);

CreateSwapChainFn               g_originalCreateSwapChain = nullptr;
CreateSwapChainForHwndFn        g_originalCreateSwapChainForHwnd = nullptr;
CreateSwapChainForCoreWindowFn  g_originalCreateSwapChainForCoreWindow = nullptr;
CreateSwapChainForCompositionFn g_originalCreateSwapChainForComposition = nullptr;

struct SwapChainQueue {
    const void*         swapChain = nullptr;   // identity only
    ID3D12CommandQueue* queue = nullptr;       // owned reference
};
constexpr int  kSwapChainQueueSlots = 8;
SwapChainQueue g_swapChainQueues[kSwapChainQueueSlots];
int            g_nextSwapChainQueueSlot = 0;
SRWLOCK        g_swapChainQueuesLock = SRWLOCK_INIT;

void RecordSwapChainQueue(IUnknown* device, const void* swapChain) {
    if (!device || !swapChain) return;

    // D3D10/11 swapchains are created on a device, not a queue; nothing to record.
    ID3D12CommandQueue* queue = nullptr;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&queue))) || !queue) return;

    AcquireSRWLockExclusive(&g_swapChainQueuesLock);
    SwapChainQueue* slot = nullptr;
    for (auto& entry : g_swapChainQueues) {
        // A swapchain address can be reused once the old one is freed.
        if (entry.swapChain == swapChain) { slot = &entry; break; }
    }
    if (!slot) {
        slot = &g_swapChainQueues[g_nextSwapChainQueueSlot];
        g_nextSwapChainQueueSlot = (g_nextSwapChainQueueSlot + 1) % kSwapChainQueueSlots;
    }
    ID3D12CommandQueue* previous = slot->queue;
    slot->swapChain = swapChain;
    slot->queue = queue;
    ReleaseSRWLockExclusive(&g_swapChainQueuesLock);

    if (previous) previous->Release();
    OVERLAY_LOG("D3D12 swapchain 0x%p created on queue 0x%p", swapChain,
                static_cast<void*>(queue));
}

} // namespace

ID3D12CommandQueue* LookupSwapChainQueue(const void* swapChain) {
    ID3D12CommandQueue* queue = nullptr;
    AcquireSRWLockShared(&g_swapChainQueuesLock);
    for (const auto& entry : g_swapChainQueues) {
        if (entry.swapChain == swapChain && entry.queue) {
            queue = entry.queue;
            queue->AddRef();
            break;
        }
    }
    ReleaseSRWLockShared(&g_swapChainQueuesLock);
    return queue;
}

namespace {

// Copies what is readable of [src, src + size) in chunks, stopping at the first
// fault. Returns the number of bytes copied.
size_t CopyReadable(void* dst, const void* src, size_t size) {
    constexpr size_t kChunk = 256;
    size_t copied = 0;
    while (copied < size) {
        const size_t n = (size - copied < kChunk) ? size - copied : kChunk;
        __try {
            memcpy(static_cast<char*>(dst) + copied, static_cast<const char*>(src) + copied, n);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            break;
        }
        copied += n;
    }
    return copied;
}

bool LooksLikePointer(uintptr_t value) {
    return value >= 0x10000 && (value % sizeof(void*)) == 0 &&
#ifdef _WIN64
           value < 0x00007FFFFFFF0000ull;
#else
           value < 0x7FFF0000u;
#endif
}

// Which candidate, if any, appears in the slots. Writes -1 if none, -2 if more
// than one distinct candidate does (ambiguous).
int MatchCandidate(const uintptr_t* slots, size_t count, ID3D12CommandQueue* const* candidates,
                   int candidateCount, size_t* offset) {
    int match = -1;
    for (size_t i = 0; i < count; ++i) {
        for (int c = 0; c < candidateCount; ++c) {
            if (slots[i] != reinterpret_cast<uintptr_t>(candidates[c])) continue;
            if (match >= 0 && match != c) return -2;
            if (match < 0) *offset = i * sizeof(void*);
            match = c;
        }
    }
    return match;
}

} // namespace

ID3D12CommandQueue* FindReferencedQueue(const void* swapChain, char* how, size_t howSize) {
    ID3D12CommandQueue* candidates[kQueueCandidateSlots];
    int candidateCount = 0;
    for (auto* slot : g_queueCandidates) {
        if (!slot) break;
        candidates[candidateCount++] = slot;
    }
    if (candidateCount == 0 || !swapChain) return nullptr;

    // DXGI keeps the queue it presents on, but not at a documented offset, and
    // in some versions one object further in (the swapchain's presentation
    // device). Search the swapchain object, then the objects it points to.
    constexpr size_t kOuterBytes = 0x800;
    constexpr size_t kInnerBytes = 0x400;
    uintptr_t outer[kOuterBytes / sizeof(uintptr_t)];
    const size_t outerCount = CopyReadable(outer, swapChain, sizeof(outer)) / sizeof(uintptr_t);

    size_t offset = 0;
    int match = MatchCandidate(outer, outerCount, candidates, candidateCount, &offset);
    if (match >= 0) {
        snprintf(how, howSize, "swapchain+0x%zX of %d candidates", offset, candidateCount);
    } else if (match == -1) {
        uintptr_t inner[kInnerBytes / sizeof(uintptr_t)];
        int found = -1;
        size_t foundOuter = 0, foundInner = 0;
        for (size_t i = 0; i < outerCount && found != -2; ++i) {
            if (!LooksLikePointer(outer[i])) continue;
            const size_t innerCount =
                CopyReadable(inner, reinterpret_cast<const void*>(outer[i]), sizeof(inner)) /
                sizeof(uintptr_t);
            size_t innerOffset = 0;
            const int m = MatchCandidate(inner, innerCount, candidates, candidateCount, &innerOffset);
            if (m == -2 || (m >= 0 && found >= 0 && m != found)) {
                found = -2;
            } else if (m >= 0 && found < 0) {
                found = m;
                foundOuter = i * sizeof(void*);
                foundInner = innerOffset;
            }
        }
        match = found;
        if (match >= 0) {
            snprintf(how, howSize, "[swapchain+0x%zX]+0x%zX of %d candidates", foundOuter,
                     foundInner, candidateCount);
        }
    }

    if (match == -2) {
        OVERLAY_LOG_ONCE("D3D12: swapchain references more than one candidate queue; not drawing");
        return nullptr;
    }
    if (match < 0) return nullptr;

    InterlockedExchange(&g_queueResolved, 1);
    candidates[match]->AddRef();
    return candidates[match];
}

bool ProcessHasVisibleWindow() {
    struct Search { DWORD pid; bool found; } search{ GetCurrentProcessId(), false };
    EnumWindows([](HWND hwnd, LPARAM param) -> BOOL {
        auto* s = reinterpret_cast<Search*>(param);
        DWORD pid = 0;
        GetWindowThreadProcessId(hwnd, &pid);
        if (pid != s->pid || !IsWindowVisible(hwnd)) return TRUE;
        RECT rect{};
        if (GetWindowRect(hwnd, &rect) && rect.right > rect.left && rect.bottom > rect.top) {
            s->found = true;
            return FALSE;
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&search));
    return search.found;
}

int QueueCandidateCount() {
    int count = 0;
    for (auto* slot : g_queueCandidates) {
        if (!slot) break;
        ++count;
    }
    return count;
}

namespace {

HRESULT STDMETHODCALLTYPE CreateSwapChainDetour(IDXGIFactory* factory, IUnknown* device,
                                                DXGI_SWAP_CHAIN_DESC* desc,
                                                IDXGISwapChain** swapChain) {
    HRESULT hr = g_originalCreateSwapChain(factory, device, desc, swapChain);
    if (SUCCEEDED(hr) && swapChain && *swapChain) RecordSwapChainQueue(device, *swapChain);
    return hr;
}

HRESULT STDMETHODCALLTYPE CreateSwapChainForHwndDetour(
    IDXGIFactory2* factory, IUnknown* device, HWND hwnd, const DXGI_SWAP_CHAIN_DESC1* desc,
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen, IDXGIOutput* output,
    IDXGISwapChain1** swapChain) {
    HRESULT hr = g_originalCreateSwapChainForHwnd(factory, device, hwnd, desc, fullscreen,
                                                  output, swapChain);
    if (SUCCEEDED(hr) && swapChain && *swapChain) RecordSwapChainQueue(device, *swapChain);
    return hr;
}

HRESULT STDMETHODCALLTYPE CreateSwapChainForCoreWindowDetour(
    IDXGIFactory2* factory, IUnknown* device, IUnknown* window, const DXGI_SWAP_CHAIN_DESC1* desc,
    IDXGIOutput* output, IDXGISwapChain1** swapChain) {
    HRESULT hr = g_originalCreateSwapChainForCoreWindow(factory, device, window, desc, output,
                                                        swapChain);
    if (SUCCEEDED(hr) && swapChain && *swapChain) RecordSwapChainQueue(device, *swapChain);
    return hr;
}

HRESULT STDMETHODCALLTYPE CreateSwapChainForCompositionDetour(
    IDXGIFactory2* factory, IUnknown* device, const DXGI_SWAP_CHAIN_DESC1* desc,
    IDXGIOutput* output, IDXGISwapChain1** swapChain) {
    HRESULT hr = g_originalCreateSwapChainForComposition(factory, device, desc, output,
                                                         swapChain);
    if (SUCCEEDED(hr) && swapChain && *swapChain) RecordSwapChainQueue(device, *swapChain);
    return hr;
}

// Hooks one factory slot. Each is optional: a missing interface or a slot that
// shares its implementation with one already hooked must not take DXGI down.
template <typename Fn>
void HookFactorySlot(void** vtable, int slot, Fn detour, Fn* original, const char* name) {
    if (!vtable || !vtable[slot]) return;
    const MH_STATUS status = MH_CreateHook(vtable[slot], reinterpret_cast<void*>(detour),
                                           reinterpret_cast<void**>(original));
    if (status != MH_OK) {
        OVERLAY_LOG("factory hook %s not installed (MinHook %d)", name, static_cast<int>(status));
    }
}

void HookFactory() {
    IDXGIFactory1* factory = nullptr;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || !factory) {
        OVERLAY_LOG("CreateDXGIFactory1 failed; D3D12 swapchain queues will be caught in flight");
        return;
    }
    void** vtable = *reinterpret_cast<void***>(factory);
    HookFactorySlot(vtable, kSlotCreateSwapChain, &CreateSwapChainDetour,
                    &g_originalCreateSwapChain, "CreateSwapChain");

    IDXGIFactory2* factory2 = nullptr;
    if (SUCCEEDED(factory->QueryInterface(IID_PPV_ARGS(&factory2))) && factory2) {
        void** vtable2 = *reinterpret_cast<void***>(factory2);
        HookFactorySlot(vtable2, kSlotCreateSwapChainForHwnd, &CreateSwapChainForHwndDetour,
                        &g_originalCreateSwapChainForHwnd, "CreateSwapChainForHwnd");
        HookFactorySlot(vtable2, kSlotCreateSwapChainForCoreWindow,
                        &CreateSwapChainForCoreWindowDetour,
                        &g_originalCreateSwapChainForCoreWindow, "CreateSwapChainForCoreWindow");
        HookFactorySlot(vtable2, kSlotCreateSwapChainForComposition,
                        &CreateSwapChainForCompositionDetour,
                        &g_originalCreateSwapChainForComposition, "CreateSwapChainForComposition");
        factory2->Release();
    }
    factory->Release();
}

enum class SetAdd { Added, Present, Full };

// Adds `value` to the first free slot unless already present.
SetAdd AddToSet(void* volatile* slots, int count, void* value) {
    for (int i = 0; i < count; ++i) {
        void* current = slots[i];
        if (current == value) return SetAdd::Present;
        if (!current) {
            current = InterlockedCompareExchangePointer(&slots[i], value, nullptr);
            if (!current) return SetAdd::Added;
            if (current == value) return SetAdd::Present;
        }
    }
    return SetAdd::Full;
}

bool InSet(void* volatile const* slots, int count, const void* value) {
    for (int i = 0; i < count; ++i) {
        if (slots[i] == value) return true;
        if (!slots[i]) return false;
    }
    return false;
}

void ConsiderQueue(ID3D12CommandQueue* queue) {
    auto* candidates = reinterpret_cast<void* volatile*>(g_queueCandidates);
    if (InSet(candidates, kQueueCandidateSlots, queue) ||
        InSet(g_queueRejected, kQueueRejectedSlots, queue)) {
        return;
    }

    // Games submit on copy and compute queues too, and other devices in the
    // process (frame generation, capture tools) have DIRECT queues of their own.
    bool usable = false;
    if (queue->GetDesc().Type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
        ID3D12Device* device = nullptr;
        IUnknown* identity = nullptr;
        if (SUCCEEDED(queue->GetDevice(IID_PPV_ARGS(&device))) && device) {
            device->QueryInterface(IID_PPV_ARGS(&identity));
            device->Release();
        }
        usable = identity && identity == g_gameDevice12;
        if (identity) identity->Release();
    }

    if (!usable) {
        AddToSet(g_queueRejected, kQueueRejectedSlots, queue);
        return;
    }
    // The reference is taken before publishing, so a reader never sees a slot
    // whose queue could be freed under it.
    queue->AddRef();
    if (AddToSet(candidates, kQueueCandidateSlots, queue) != SetAdd::Added) {
        queue->Release();
        return;
    }
    OVERLAY_LOG("D3D12 candidate DIRECT queue 0x%p", static_cast<void*>(queue));
}

void STDMETHODCALLTYPE ExecuteCommandListsDetour(ID3D12CommandQueue* queue, UINT count,
                                                ID3D12CommandList* const* lists) {
    // Hot path: once the swapchain's queue is known this is a single load and a
    // predictable branch.
    if (!g_queueResolved && queue && g_gameDevice12) ConsiderQueue(queue);
    g_originalExecuteCommandLists(queue, count, lists);
}

// Installs the queue hook on a worker thread. MinHook suspends threads when
// enabling a hook, so doing this from inside the game's Present would risk
// deadlocking against ourselves.
DWORD WINAPI InstallQueueHookThread(LPVOID parameter) {
    auto* device = static_cast<ID3D12Device*>(parameter);

    // Read the vtable from a throwaway queue on the game's own device rather
    // than spinning up a second D3D12 device just to look at it.
    D3D12_COMMAND_QUEUE_DESC desc{};
    desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;

    ID3D12CommandQueue* probe = nullptr;
    HRESULT hr = device->CreateCommandQueue(&desc, IID_PPV_ARGS(&probe));
    if (FAILED(hr) || !probe) {
        OVERLAY_LOG("probe command queue creation failed: 0x%08lX", static_cast<unsigned long>(hr));
        device->Release();
        return 1;
    }

    void** vtable = *reinterpret_cast<void***>(probe);
    bool ok = MH_CreateHook(vtable[kSlotExecuteCommandLists],
                            reinterpret_cast<void*>(&ExecuteCommandListsDetour),
                            reinterpret_cast<void**>(&g_originalExecuteCommandLists)) == MH_OK;
    if (ok) ok = MH_EnableHook(vtable[kSlotExecuteCommandLists]) == MH_OK;

    probe->Release();
    device->Release();

    OVERLAY_LOG(ok ? "ID3D12CommandQueue::ExecuteCommandLists hooked"
                   : "failed to hook ExecuteCommandLists");
    return ok ? 0 : 1;
}

void RequestQueueHook(ID3D12Device* device) {
    if (InterlockedExchange(&g_queueHookRequested, 1) != 0) return;

    device->AddRef();   // released by the worker
    HANDLE thread = CreateThread(nullptr, 0, InstallQueueHookThread, device, 0, nullptr);
    if (thread) {
        CloseHandle(thread);
    } else {
        device->Release();
        OVERLAY_LOG("could not start queue hook thread: %lu", GetLastError());
    }
}

// Resolves the swapchain's API and publishes the adapter it lives on.
//
// This runs before either renderer initializes, because the host needs the
// adapter LUID to create its device on the right GPU - and for D3D12 the
// renderer cannot start at all until a command queue has been captured, which
// takes at least one more frame.
void PublishDeviceInfo(IDXGISwapChain* swapChain, SharedState* state) {
    // D3D10 is checked *before* D3D11, and the order is load-bearing. On modern
    // Windows the D3D10 runtime is layered on top of D3D11 ("10-on-11"), so a
    // genuine D3D10 device also answers a QI for ID3D11Device - a D3D11-first
    // check would misclassify every D3D10 game as D3D11 and then fail to open
    // the texture with the hybrid device. A native D3D11 device, by contrast,
    // never exposes ID3D10Device, so this ordering catches D3D10 precisely while
    // leaving real D3D11 games to fall through.
    //
    // D3D10 also predates NT-handle sharing, which is why it needs the
    // host-side legacy-shared texture rather than the D3D11 path's NT handle.
    ID3D10Device* device10 = nullptr;
    if (SUCCEEDED(swapChain->GetDevice(IID_PPV_ARGS(&device10))) && device10) {
        IDXGIDevice* dxgiDevice = nullptr;
        if (SUCCEEDED(device10->QueryInterface(IID_PPV_ARGS(&dxgiDevice)))) {
            IDXGIAdapter* adapter = nullptr;
            if (SUCCEEDED(dxgiDevice->GetAdapter(&adapter))) {
                DXGI_ADAPTER_DESC desc{};
                if (SUCCEEDED(adapter->GetDesc(&desc))) {
                    LARGE_INTEGER luid{};
                    luid.LowPart = desc.AdapterLuid.LowPart;
                    luid.HighPart = desc.AdapterLuid.HighPart;
                    state->adapterLuid = static_cast<uint64_t>(luid.QuadPart);
                    OVERLAY_LOG("D3D10 game on %ls (LUID 0x%016llX)", desc.Description,
                                static_cast<unsigned long long>(state->adapterLuid));
                }
                adapter->Release();
            }
            dxgiDevice->Release();
        }
        device10->Release();
        g_api = GraphicsApi::D3D10;
        state->graphicsApi = kGraphicsApiD3D10;
        return;
    }

    ID3D11Device* device11 = nullptr;
    if (SUCCEEDED(swapChain->GetDevice(IID_PPV_ARGS(&device11))) && device11) {
        IDXGIDevice* dxgiDevice = nullptr;
        if (SUCCEEDED(device11->QueryInterface(IID_PPV_ARGS(&dxgiDevice)))) {
            IDXGIAdapter* adapter = nullptr;
            if (SUCCEEDED(dxgiDevice->GetAdapter(&adapter))) {
                DXGI_ADAPTER_DESC desc{};
                if (SUCCEEDED(adapter->GetDesc(&desc))) {
                    LARGE_INTEGER luid{};
                    luid.LowPart = desc.AdapterLuid.LowPart;
                    luid.HighPart = desc.AdapterLuid.HighPart;
                    state->adapterLuid = static_cast<uint64_t>(luid.QuadPart);
                    OVERLAY_LOG("D3D11 game on %ls (LUID 0x%016llX)", desc.Description,
                                static_cast<unsigned long long>(state->adapterLuid));
                }
                adapter->Release();
            }
            dxgiDevice->Release();
        }
        device11->Release();
        g_api = GraphicsApi::D3D11;
        state->graphicsApi = kGraphicsApiD3D11;
        return;
    }

    ID3D12Device* device12 = nullptr;
    if (SUCCEEDED(swapChain->GetDevice(IID_PPV_ARGS(&device12))) && device12) {
        const LUID luid = device12->GetAdapterLuid();
        LARGE_INTEGER wide{};
        wide.LowPart = luid.LowPart;
        wide.HighPart = luid.HighPart;
        state->adapterLuid = static_cast<uint64_t>(wide.QuadPart);
        OVERLAY_LOG("D3D12 game (LUID 0x%016llX)",
                    static_cast<unsigned long long>(state->adapterLuid));

        g_api = GraphicsApi::D3D12;
        state->graphicsApi = kGraphicsApiD3D12;

        IUnknown* identity = nullptr;
        if (SUCCEEDED(device12->QueryInterface(IID_PPV_ARGS(&identity)))) {
            // Kept for the life of the process; the device outlives the payload's use of it.
            g_gameDevice12 = identity;
        }
        RequestQueueHook(device12);
        device12->Release();
        return;
    }

    // state->graphicsApi is left alone: another path (D3D8/9, OpenGL, Vulkan)
    // may already have published the API the game really draws with, and some
    // unrelated swapchain in the process must not overwrite it.
    g_api = GraphicsApi::Unsupported;
    OVERLAY_LOG_ONCE("swapchain belongs to neither ID3D11Device nor ID3D12Device; unsupported");
}

void PublishSwapChainInfo(IDXGISwapChain* swapChain, SharedState* state) {
    DXGI_SWAP_CHAIN_DESC desc{};
    if (FAILED(swapChain->GetDesc(&desc))) return;

    state->gameHwnd = reinterpret_cast<uint64_t>(desc.OutputWindow);
    state->gameWidth = desc.BufferDesc.Width;
    state->gameHeight = desc.BufferDesc.Height;

    // The swapchain's output window is the one that receives input, so this is
    // the earliest point at which we know what to subclass.
    InstallInputHook(desc.OutputWindow);
    // Publishing the size here rather than lazily during rendering is what
    // breaks the startup cycle: the host needs our dimensions before it can
    // create the texture, and we need its texture before we can render.
    InterlockedIncrement(reinterpret_cast<volatile LONG*>(&state->swapchainGeneration));

    OVERLAY_LOG("swapchain published: %ux%u hwnd=0x%llX gen=%u",
                desc.BufferDesc.Width, desc.BufferDesc.Height,
                static_cast<unsigned long long>(state->gameHwnd), state->swapchainGeneration);
}

// The host bumps hostHeartbeat continuously. If it stops, the host has died or
// been killed, and the payload must stop compositing rather than leave a frozen
// frame pasted over the game forever.
//
// GetTickCount64 reads shared user data rather than making a syscall, so this
// is affordable on every Present even at several thousand frames per second.
} // namespace

bool HostIsAlive(const SharedState* state) {
    static uint32_t lastSeen = 0;
    static ULONGLONG lastChangeTick = 0;

    const uint32_t heartbeat = state->hostHeartbeat;
    const ULONGLONG now = GetTickCount64();

    if (heartbeat != lastSeen) {
        lastSeen = heartbeat;
        lastChangeTick = now;
        return true;
    }

    if (lastChangeTick == 0) {
        lastChangeTick = now;
        return true;
    }

    constexpr ULONGLONG kHostTimeoutMs = 2000;
    return (now - lastChangeTick) < kHostTimeoutMs;
}

namespace {

void OnPresent(IDXGISwapChain* swapChain, UINT flags) {
    // DXGI_PRESENT_TEST is a "can I present?" probe that must not produce any
    // output; drawing on it would be both wrong and wasteful.
    if (flags & DXGI_PRESENT_TEST) return;
    if (tls_inPresent) return;

    SharedState* state = GetSharedState();
    if (!state) return;

    InterlockedIncrement(reinterpret_cast<volatile LONG*>(&state->presentCount));

    if (!TryAcquireSRWLockExclusive(&g_presentLock)) return;
    tls_inPresent = true;

    // Resolve the API and publish the adapter before anything else. On D3D12
    // the renderer cannot start until a command queue has been captured, and
    // the host must not be left waiting on an adapter LUID until then.
    static bool published = false;
    if (g_api == GraphicsApi::Unknown) {
        PublishDeviceInfo(swapChain, state);
    }
    if (!published && g_api != GraphicsApi::Unknown && g_api != GraphicsApi::Unsupported) {
        published = true;
        PublishSwapChainInfo(swapChain, state);
    }

    const bool hostAlive = HostIsAlive(state);

    switch (g_api) {
    case GraphicsApi::D3D10:
        if (g_renderer10.EnsureInitialized(swapChain, state) && hostAlive) {
            g_renderer10.Render(swapChain, state);
        }
        break;

    case GraphicsApi::D3D11:
        if (g_renderer.EnsureInitialized(swapChain, state) && hostAlive) {
            g_renderer.Render(swapChain, state);
        }
        break;

    case GraphicsApi::D3D12:
        if (g_renderer12.EnsureInitialized(swapChain, state) && hostAlive) {
            g_renderer12.Render(swapChain, state);
        }
        break;

    default:
        break;
    }

    if (!hostAlive && state->inputCapture) {
        // A host that dies while holding capture would otherwise leave the game
        // permanently unable to receive its own input.
        ForceReleaseCapture();
    }

    tls_inPresent = false;
    ReleaseSRWLockExclusive(&g_presentLock);
}

HRESULT STDMETHODCALLTYPE PresentDetour(IDXGISwapChain* swapChain, UINT syncInterval, UINT flags) {
    OnPresent(swapChain, flags);
    return g_originalPresent(swapChain, syncInterval, flags);
}

HRESULT STDMETHODCALLTYPE Present1Detour(IDXGISwapChain1* swapChain, UINT syncInterval,
                                         UINT flags, const DXGI_PRESENT_PARAMETERS* params) {
    OnPresent(swapChain, flags);
    return g_originalPresent1(swapChain, syncInterval, flags, params);
}

HRESULT STDMETHODCALLTYPE ResizeBuffersDetour(IDXGISwapChain* swapChain, UINT bufferCount,
                                              UINT width, UINT height, DXGI_FORMAT format,
                                              UINT flags) {
    // Drop our cached views *and* the references we hold on the old buffers
    // first: an outstanding reference makes ResizeBuffers fail outright.
    // Blocking here is fine: a resize is rare, and another thread's compositing
    // must not be mid-frame on the buffers being dropped.
    AcquireSRWLockExclusive(&g_presentLock);
    g_renderer10.OnResizeBuffers();
    g_renderer.OnResizeBuffers();
    g_renderer12.OnResizeBuffers();
    ReleaseSRWLockExclusive(&g_presentLock);

    HRESULT hr = g_originalResizeBuffers(swapChain, bufferCount, width, height, format, flags);

    if (SUCCEEDED(hr)) {
        if (SharedState* state = GetSharedState()) {
            PublishSwapChainInfo(swapChain, state);
        }
    }
    return hr;
}

// Creates a throwaway swapchain purely to read the DXGI vtable. The interfaces
// are released immediately; the function pointers stay valid because they live
// in dxgi.dll, which remains loaded for the life of the process.
bool CaptureVtables(void**& swapChainVtable, void**& swapChain1Vtable) {
    WNDCLASSEXW wc{ sizeof(wc) };
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"AvaloniaOverlayProbe";
    RegisterClassExW(&wc);

    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"", WS_OVERLAPPEDWINDOW,
                                0, 0, 1, 1, nullptr, nullptr, wc.hInstance, nullptr);
    if (!hwnd) {
        OVERLAY_LOG("probe window creation failed: %lu", GetLastError());
        return false;
    }

    DXGI_SWAP_CHAIN_DESC scd{};
    scd.BufferCount = 1;
    scd.BufferDesc.Width = 1;
    scd.BufferDesc.Height = 1;
    scd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.OutputWindow = hwnd;
    scd.SampleDesc.Count = 1;
    scd.Windowed = TRUE;
    scd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* context = nullptr;
    IDXGISwapChain* swapChain = nullptr;

    const D3D_DRIVER_TYPE driverTypes[] = { D3D_DRIVER_TYPE_HARDWARE, D3D_DRIVER_TYPE_WARP };
    HRESULT hr = E_FAIL;
    for (D3D_DRIVER_TYPE type : driverTypes) {
        hr = D3D11CreateDeviceAndSwapChain(nullptr, type, nullptr, 0, nullptr, 0,
                                           D3D11_SDK_VERSION, &scd, &swapChain,
                                           &device, nullptr, &context);
        if (SUCCEEDED(hr)) break;
    }

    if (FAILED(hr) || !swapChain) {
        OVERLAY_LOG("probe swapchain creation failed: 0x%08lX", static_cast<unsigned long>(hr));
        DestroyWindow(hwnd);
        return false;
    }

    swapChainVtable = *reinterpret_cast<void***>(swapChain);

    IDXGISwapChain1* swapChain1 = nullptr;
    if (SUCCEEDED(swapChain->QueryInterface(IID_PPV_ARGS(&swapChain1)))) {
        swapChain1Vtable = *reinterpret_cast<void***>(swapChain1);
        swapChain1->Release();
    } else {
        swapChain1Vtable = nullptr;
        OVERLAY_LOG("IDXGISwapChain1 unavailable; Present1 will not be hooked");
    }

    if (context) context->Release();
    if (device) device->Release();
    swapChain->Release();
    DestroyWindow(hwnd);
    return true;
}

// --- late D3D8/D3D9 hooking ------------------------------------------------
//
// D3D8 and D3D9 can only be armed once the game's own d3d8/d3d9.dll is loaded:
// InstallD3D8/9Hooks resolve Direct3DCreate8/9 from that module to read the
// shared IDirect3D::CreateDevice slot and hook it. Unlike DXGI (which we probe
// with our own D3D11 device) or Vulkan (which we force-load), the fixed-function
// paths cannot be armed before the game loads their runtime. A game attached to
// at startup has usually not done so yet, so a single install attempt at inject
// time silently finds nothing.
//
// Rather than poll, we hook LoadLibraryExW and re-run the fixed-function
// installers the instant a module load completes: as soon as d3d8/d3d9.dll
// appears we arm the CreateDevice hook, which then fires when the game creates
// its device. LoadLibraryW, LoadLibraryA and LoadLibraryExA all funnel through
// LoadLibraryExW inside kernel32, so this one target catches every load path.

using LoadLibraryExWFn = HMODULE(WINAPI*)(LPCWSTR, HANDLE, DWORD);
LoadLibraryExWFn g_originalLoadLibraryExW = nullptr;
CRITICAL_SECTION g_armCs;
bool             g_armCsInit = false;
thread_local bool tls_arming = false;

// Arms the fixed-function CreateDevice hooks. Serialized across game threads
// (MinHook is not safe to call concurrently) and guarded against reentrancy
// because Direct3DCreate8/9 can themselves LoadLibrary while we are inside them.
void ArmFixedFunctionHooks() {
    if (tls_arming) return;
    tls_arming = true;
    EnterCriticalSection(&g_armCs);
    InstallD3D9Hooks(/*mayBeRunning=*/false);
    InstallD3D8Hooks(/*mayBeRunning=*/false);
    LeaveCriticalSection(&g_armCs);
    tls_arming = false;
}

HMODULE WINAPI LoadLibraryExWDetour(LPCWSTR name, HANDLE file, DWORD flags) {
    HMODULE module = g_originalLoadLibraryExW(name, file, flags);
    // The original has returned, so the loader lock is released and it is safe to
    // touch MinHook. The game has not been handed the module yet, so if this load
    // brought in d3d8/d3d9.dll we arm CreateDevice before the game can call it.
    if (module) ArmFixedFunctionHooks();
    return module;
}

// Hooks kernel32!LoadLibraryExW so newly loaded d3d8/d3d9.dll modules are picked
// up. Installed last, after every other MinHook call in InstallHooks has
// completed single-threaded, so no detour can be firing while setup runs.
bool InstallModuleLoadHook() {
    if (!g_armCsInit) { InitializeCriticalSection(&g_armCs); g_armCsInit = true; }

    HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
    if (!kernel32) return false;
    void* target = reinterpret_cast<void*>(GetProcAddress(kernel32, "LoadLibraryExW"));
    if (!target) return false;

    if (MH_CreateHook(target, reinterpret_cast<void*>(&LoadLibraryExWDetour),
                      reinterpret_cast<void**>(&g_originalLoadLibraryExW)) != MH_OK) {
        OVERLAY_LOG("failed to hook LoadLibraryExW");
        return false;
    }
    if (MH_EnableHook(target) != MH_OK) {
        OVERLAY_LOG("failed to enable LoadLibraryExW hook");
        return false;
    }
    OVERLAY_LOG("LoadLibraryExW hooked; will arm D3D8/9 when their runtime loads");
    return true;
}

} // namespace

bool InstallHooks() {
    if (g_hooksInstalled) return true;

    if (MH_Initialize() != MH_OK) {
        OVERLAY_LOG("MH_Initialize failed");
        return false;
    }

    // Vulkan, OpenGL, D3D9 and D3D8 first, and independently: a game using one
    // of those may have no usable D3D11 device to probe the DXGI vtable with,
    // and failing that probe must not take those paths down with it. The
    // fixed-function D3D8/9 paths in particular share nothing with DXGI.
    const bool vulkanHooked = InstallVulkanHooks();
    const bool openglHooked = InstallOpenGLHooks();
    // A game already showing a window was attached to while running; its D3D8/9
    // device may already exist, beyond the reach of the CreateDevice hooks.
    const bool running = ProcessHasVisibleWindow();
    const bool d3d9Hooked = InstallD3D9Hooks(running);
    const bool d3d8Hooked = InstallD3D8Hooks(running);

    void** vtable = nullptr;
    void** vtable1 = nullptr;
    if (!CaptureVtables(vtable, vtable1)) {
        if (vulkanHooked || openglHooked || d3d9Hooked || d3d8Hooked) {
            g_hooksInstalled = true;
            OVERLAY_LOG("DXGI probe failed but non-DXGI hooks are live (Vulkan:%d OpenGL:%d D3D9:%d D3D8:%d)",
                        vulkanHooked, openglHooked, d3d9Hooked, d3d8Hooked);
            // Install last: all other MinHook calls above are done single-threaded,
            // so no detour can fire concurrently while the LoadLibrary hook installs.
            InstallModuleLoadHook();
            // Last of all: the host resumes a suspended game on this signal.
            if (SharedState* state = GetSharedState()) state->dllAttached = 1;
            return true;
        }
        MH_Uninitialize();
        return false;
    }

    // MinHook patches the target function itself rather than swapping the
    // vtable pointer, so we coexist with other overlays already hooked into
    // the same process instead of clobbering them.
    bool ok = true;
    ok &= MH_CreateHook(vtable[kSlotPresent], reinterpret_cast<void*>(&PresentDetour),
                        reinterpret_cast<void**>(&g_originalPresent)) == MH_OK;
    ok &= MH_CreateHook(vtable[kSlotResizeBuffers], reinterpret_cast<void*>(&ResizeBuffersDetour),
                        reinterpret_cast<void**>(&g_originalResizeBuffers)) == MH_OK;
    if (vtable1) {
        ok &= MH_CreateHook(vtable1[kSlotPresent1], reinterpret_cast<void*>(&Present1Detour),
                            reinterpret_cast<void**>(&g_originalPresent1)) == MH_OK;
    }

    if (!ok) {
        OVERLAY_LOG("MH_CreateHook failed");
        MH_Uninitialize();
        return false;
    }

    // Optional: without them D3D12 falls back to catching a queue in flight.
    HookFactory();

    if (MH_EnableHook(MH_ALL_HOOKS) != MH_OK) {
        OVERLAY_LOG("MH_EnableHook failed");
        MH_Uninitialize();
        return false;
    }

    g_hooksInstalled = true;
    OVERLAY_LOG("hooks installed (Present%s, ResizeBuffers%s%s%s%s)",
                vtable1 ? ", Present1" : "", vulkanHooked ? ", Vulkan" : "",
                openglHooked ? ", OpenGL" : "", d3d9Hooked ? ", D3D9" : "",
                d3d8Hooked ? ", D3D8" : "");
    // Install last: all other MinHook calls above are done single-threaded, so no
    // detour can fire concurrently while the LoadLibrary hook installs.
    InstallModuleLoadHook();
    // Last of all: the host resumes a suspended game on this signal, and every
    // hook - the ones that catch device creation included - must be live by then.
    if (SharedState* state = GetSharedState()) {
        state->dllAttached = 1;
    }
    return true;
}

void RemoveHooks() {
    if (!g_hooksInstalled) return;

    RemoveInputHook();

    // Disable LoadLibraryExW along with everything else so no further module load
    // can re-arm the fixed-function hooks while we are tearing down.
    MH_DisableHook(MH_ALL_HOOKS);

    // The game's render thread may be inside a detour right now. MinHook's
    // disable does not wait for that, so give in-flight calls a moment to
    // unwind before we tear down the resources they are using.
    Sleep(100);

    g_renderer10.Shutdown();
    g_renderer.Shutdown();
    g_renderer12.Shutdown();
    for (auto& slot : g_queueCandidates) {
        if (ID3D12CommandQueue* queue = static_cast<ID3D12CommandQueue*>(
                InterlockedExchangePointer(reinterpret_cast<void* volatile*>(&slot), nullptr))) {
            queue->Release();
        }
    }
    for (auto& slot : g_queueRejected) slot = nullptr;
    g_queueResolved = 0;
    RemoveVulkanHooks();
    RemoveOpenGLHooks();
    RemoveD3D9Hooks();
    RemoveD3D8Hooks();
    MH_Uninitialize();
    g_hooksInstalled = false;

    if (g_armCsInit) {
        DeleteCriticalSection(&g_armCs);
        g_armCsInit = false;
    }

    if (SharedState* state = GetSharedState()) {
        state->dllAttached = 0;
    }
    OVERLAY_LOG("hooks removed");
}

} // namespace overlay
