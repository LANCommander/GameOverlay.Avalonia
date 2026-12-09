#pragma once

#include <d3d12.h>
#include <dxgi1_4.h>
#include <cstdint>

#include "shared_state.h"

namespace overlay {

// Composites the overlay onto a D3D12 game's backbuffer.
//
// D3D12 makes this materially harder than D3D11:
//
//   * There is no immediate context. We record our own command list and submit
//     it on the queue the swapchain presents on, after the game's own work for
//     that frame. Any other queue - a second DIRECT queue on the same device, or
//     one belonging to another device in the process (frame generation, capture
//     tools) - races the game for the backbuffer or is simply invalid, and the
//     driver answers with device removal.
//   * DXGI does not expose that queue, so the factory's CreateSwapChain* calls
//     are hooked to record it (LookupSwapChainQueue). For a swapchain created
//     before the payload arrived, the DIRECT queues seen in ExecuteCommandLists
//     are candidates and the one the swapchain object references is used
//     (FindReferencedQueue); with no unambiguous match, nothing is drawn.
//   * The backbuffer is in PRESENT state when Present is called, so we must
//     transition it to RENDER_TARGET and back around our draw.
//   * Command allocators cannot be reset while the GPU is still consuming
//     them, so each backbuffer gets its own and we skip a frame rather than
//     block if one is still in flight.
//
// No reference to the swapchain or its buffers is held between frames. A held
// reference keeps a swapchain alive after the game releases it, and DXGI then
// refuses to create the replacement for the same window (games recreate their
// swapchain on mode switches). Descriptors are not reference-counted, so the
// RTV is simply rewritten every frame against a freshly fetched buffer.
class D3D12Renderer {
public:
    // Binds to the game's device and the swapchain's queue. Safe to call every
    // frame; returns false until it can do useful work.
    bool EnsureInitialized(IDXGISwapChain* swapChain, SharedState* state);

    void Render(IDXGISwapChain* swapChain, SharedState* state);

    // The swapchain buffers are about to be recreated.
    void OnResizeBuffers();

    void Shutdown();

    bool initialized() const { return initialized_; }

private:
    // DXGI_MAX_SWAP_CHAIN_BUFFERS.
    static constexpr uint32_t kMaxBuffers = 16;

    bool BindQueue(IDXGISwapChain* swapChain);
    bool CreatePipeline();
    bool EnsurePipelineState(DXGI_FORMAT format);
    bool EnsureSharedTexture(SharedState* state);
    bool EnsureFences(SharedState* state);
    void ReleaseSharedTexture();
    void WaitForIdle();

    ID3D12Device*              device_ = nullptr;
    ID3D12CommandQueue*        queue_ = nullptr;
    // Identity only - never dereferenced, never AddRef'd. A change means the
    // game created a new swapchain and the queue must be re-resolved.
    const void*                boundSwapChain_ = nullptr;
    // What the last late-attach queue scan looked at, so it re-runs only when
    // a new candidate queue or a new swapchain turns up.
    const void*                scannedSwapChain_ = nullptr;
    int                        scannedCandidates_ = -1;

    ID3D12RootSignature*       rootSignature_ = nullptr;
    ID3DBlob*                  vsBlob_ = nullptr;
    ID3DBlob*                  psBlob_ = nullptr;
    ID3D12PipelineState*       pipelineState_ = nullptr;
    DXGI_FORMAT                pipelineFormat_ = DXGI_FORMAT_UNKNOWN;

    ID3D12DescriptorHeap*      rtvHeap_ = nullptr;
    uint32_t                   rtvSize_ = 0;

    ID3D12CommandAllocator*    allocators_[kMaxBuffers]{};
    uint64_t                   fenceValues_[kMaxBuffers]{};
    ID3D12GraphicsCommandList* commandList_ = nullptr;

    ID3D12Fence*               fence_ = nullptr;
    uint64_t                   fenceCounter_ = 0;

    // The host's texture, opened straight into D3D12. No private copy is
    // needed here: the fence pair guarantees the host is not writing while we
    // read, which is what the D3D11 path used a keyed mutex for.
    ID3D12Resource*            sharedTexture_ = nullptr;
    ID3D12DescriptorHeap*      srvHeap_ = nullptr;
    uint64_t                   openedHandle_ = 0;

    // produce: signalled by the host when a frame is ready.
    // consume: signalled by us once the GPU has finished reading it.
    ID3D12Fence*               produceFence_ = nullptr;
    ID3D12Fence*               consumeFence_ = nullptr;
    uint64_t                   openedProduceHandle_ = 0;
    uint64_t                   lastConsumedValue_ = 0;

    bool initialized_ = false;
    bool pipelineFailed_ = false;
};

} // namespace overlay
