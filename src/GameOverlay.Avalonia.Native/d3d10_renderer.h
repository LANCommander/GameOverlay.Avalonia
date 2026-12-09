#pragma once

#include <d3d10_1.h>
#include <dxgi1_2.h>
#include <cstdint>

#include "shared_state.h"

namespace overlay {

// Composites the host's shared texture onto a Direct3D 10 game's backbuffer.
//
// Same shape as D3D11Renderer - copy the host's texture into a private one, then
// draw a fullscreen triangle, restoring all game state - but D3D10 differs in
// two ways that matter here:
//
//   * The device *is* the immediate context: there is no ID3D10DeviceContext.
//   * D3D10 predates NT-handle sharing, and it cannot open a legacy texture with
//     a keyed mutex that D3D11 created either. The host publishes a plain legacy
//     (GetSharedHandle) texture, and the two sides take turns by frame number
//     (produceFenceValue / legacyConsumedFrame in shared_state.h). An event
//     query tells us when our copy out of it has finished, and only then is the
//     frame reported back.
//
// Every method runs on the game's render thread inside the Present hook, so the
// same hard rules apply: no heap allocation, no blocking wait, no Flush.
class D3D10Renderer {
public:
    bool EnsureInitialized(IDXGISwapChain* swapChain, SharedState* state);
    void Render(IDXGISwapChain* swapChain, SharedState* state);
    void OnResizeBuffers();
    void Shutdown();

    bool initialized() const { return initialized_; }

private:
    bool CreatePipeline();
    bool OpenSharedTexture(SharedState* state);
    bool EnsureRenderTarget(IDXGISwapChain* swapChain);
    void ReleaseSharedTexture();

    // Reports finished copies back to the host. Called every frame.
    void ServiceCopy(SharedState* state);

    ID3D10Device1* device_ = nullptr;

    ID3D10VertexShader*      vs_ = nullptr;
    ID3D10PixelShader*       ps_ = nullptr;
    ID3D10SamplerState*      sampler_ = nullptr;
    ID3D10BlendState*        blend_ = nullptr;
    ID3D10RasterizerState*   raster_ = nullptr;
    ID3D10DepthStencilState* depth_ = nullptr;

    // The host's texture and our private copy of it. Drawing from the copy is
    // what lets a frame still in flight degrade to "redraw the last frame"
    // rather than block the game or flicker.
    ID3D10Texture2D*          sharedTex_ = nullptr;
    ID3D10Query*              copyDone_ = nullptr;
    uint32_t                  copyInFlight_ = 0;    // frame being copied, 0 = none
    uint32_t                  lastTakenFrame_ = 0;  // newest frame copied or skipped
    ID3D10Texture2D*          privateTex_ = nullptr;
    ID3D10ShaderResourceView* privateSrv_ = nullptr;
    bool                      privateTexHasContent_ = false;

    ID3D10RenderTargetView* rtv_ = nullptr;
    ID3D10Texture2D*        rtvBackbuffer_ = nullptr;

    uint64_t openedHandle_ = 0;
    uint32_t openedTexWidth_ = 0;
    uint32_t openedTexHeight_ = 0;

    bool initialized_ = false;
    bool pipelineFailed_ = false;
};

} // namespace overlay
