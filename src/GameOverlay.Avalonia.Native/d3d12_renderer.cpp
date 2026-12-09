#include "d3d12_renderer.h"

#include <d3dcompiler.h>
#include "hooks.h"
#include "log.h"

#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "d3dcompiler.lib")

namespace overlay {
namespace {

// Same fullscreen triangle as the D3D11 compositor: generated from
// SV_VertexID, no vertex buffer, no input layout.
const char kShaderSrc[] = R"(
struct VSOut { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

VSOut VSMain(uint id : SV_VertexID)
{
    VSOut o;
    o.uv  = float2((id << 1) & 2, id & 2);
    o.pos = float4(o.uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    return o;
}

Texture2D    overlayTex : register(t0);
SamplerState overlaySmp : register(s0);

float4 PSMain(VSOut i) : SV_Target
{
    return overlayTex.Sample(overlaySmp, i.uv);
}
)";

DXGI_FORMAT StripSrgb(DXGI_FORMAT format) {
    switch (format) {
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8X8_UNORM;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:   return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:   return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_B8G8R8X8_TYPELESS:   return DXGI_FORMAT_B8G8R8X8_UNORM;
    default:                              return format;
    }
}

template <typename T>
void SafeRelease(T*& ptr) {
    if (ptr) { ptr->Release(); ptr = nullptr; }
}

} // namespace

// COM identity: two interface pointers are the same object exactly when their
// IUnknowns are equal. Wrapping layers (Streamline, capture tools) can hand out
// different pointers for the same device, so raw pointer equality is not enough.
static bool SameComObject(IUnknown* a, IUnknown* b) {
    if (!a || !b) return false;
    if (a == b) return true;
    IUnknown* ua = nullptr;
    IUnknown* ub = nullptr;
    a->QueryInterface(IID_PPV_ARGS(&ua));
    b->QueryInterface(IID_PPV_ARGS(&ub));
    const bool same = ua && ua == ub;
    if (ua) ua->Release();
    if (ub) ub->Release();
    return same;
}

bool D3D12Renderer::EnsureInitialized(IDXGISwapChain* swapChain, SharedState* state) {
    if (initialized_ && swapChain == boundSwapChain_) return true;
    if (pipelineFailed_) return false;

    if (!device_) {
        HRESULT hr = swapChain->GetDevice(IID_PPV_ARGS(&device_));
        if (FAILED(hr) || !device_) {
            OVERLAY_LOG_ONCE("GetDevice(ID3D12Device) failed: 0x%08lX", static_cast<unsigned long>(hr));
            pipelineFailed_ = true;
            return false;
        }
    }

    // A new swapchain (the game recreated it, or presents to several) may have
    // been created on a different queue, so the queue is re-resolved for each.
    if (!BindQueue(swapChain)) return false;
    boundSwapChain_ = swapChain;

    if (initialized_) return true;

    if (!CreatePipeline()) {
        pipelineFailed_ = true;
        return false;
    }

    state->graphicsApi = kGraphicsApiD3D12;
    initialized_ = true;
    OVERLAY_LOG("D3D12 renderer initialized");
    return true;
}

bool D3D12Renderer::BindQueue(IDXGISwapChain* swapChain) {
    // The queue the swapchain was created on, recorded by the factory hooks. It
    // is the only queue whose submissions are ordered against this swapchain's
    // Present.
    ID3D12CommandQueue* queue = LookupSwapChainQueue(swapChain);
    if (queue && queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT) {
        OVERLAY_LOG_ONCE("swapchain queue is not a DIRECT queue (type %d)",
                         static_cast<int>(queue->GetDesc().Type));
        SafeRelease(queue);
    }

    char source[96] = "swapchain creation";
    if (!queue) {
        // Late attach: the swapchain predates the factory hooks. Of the DIRECT
        // queues caught in ExecuteCommandLists, use the one the swapchain object
        // references. Guessing is not an option: Unreal keeps several DIRECT
        // queues, and drawing on the wrong one takes the device down. The scan
        // re-runs only when a new candidate turns up.
        const int candidates = QueueCandidateCount();
        if (candidates != scannedCandidates_ || swapChain != scannedSwapChain_) {
            scannedCandidates_ = candidates;
            scannedSwapChain_ = swapChain;
            queue = FindReferencedQueue(swapChain, source, sizeof(source));
            if (!queue && candidates > 0) {
                OVERLAY_LOG("D3D12: none of %d candidate queues is referenced by swapchain 0x%p",
                            candidates, static_cast<void*>(swapChain));
            }
        }
        if (queue) {
            ID3D12Device* queueDevice = nullptr;
            const bool sameDevice = SUCCEEDED(queue->GetDevice(IID_PPV_ARGS(&queueDevice))) &&
                                    queueDevice && SameComObject(queueDevice, device_);
            SafeRelease(queueDevice);
            if (!sameDevice) SafeRelease(queue);
        }
    }

    if (!queue) {
        OVERLAY_LOG_ONCE("D3D12: no usable command queue yet; waiting");
        return false;
    }

    if (queue != queue_) {
        // Work already queued on the old queue must not be overtaken.
        if (queue_) WaitForIdle();
        SafeRelease(queue_);
        queue_ = queue;
        for (auto& value : fenceValues_) value = 0;
        OVERLAY_LOG("D3D12 queue bound from %s (0x%p)", source, static_cast<void*>(queue_));
    } else {
        queue->Release();
    }
    return true;
}

bool D3D12Renderer::EnsureFences(SharedState* state) {
    // Our own fence, published for the host to open. It tells the host when the
    // GPU has finished reading a frame, so it knows when the texture is free to
    // overwrite - the half of the keyed-mutex handshake D3D12 cannot express.
    if (!consumeFence_) {
        if (FAILED(device_->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&consumeFence_)))) {
            OVERLAY_LOG_ONCE("CreateFence(SHARED) failed");
            return false;
        }

        HANDLE handle = nullptr;
        HRESULT hr = device_->CreateSharedHandle(consumeFence_, nullptr, GENERIC_ALL, nullptr, &handle);
        if (FAILED(hr) || !handle) {
            OVERLAY_LOG_ONCE("CreateSharedHandle(consume fence) failed: 0x%08lX",
                             static_cast<unsigned long>(hr));
            return false;
        }
        // Valid in this process; the host duplicates it out.
        state->consumeFenceHandle = reinterpret_cast<uint64_t>(handle);
        OVERLAY_LOG("published consume fence handle 0x%llX",
                    static_cast<unsigned long long>(state->consumeFenceHandle));
    }

    const uint64_t produceHandle = state->produceFenceHandle;
    if (produceHandle == 0) return false;

    if (!produceFence_ || produceHandle != openedProduceHandle_) {
        if (produceFence_) { produceFence_->Release(); produceFence_ = nullptr; }

        HRESULT hr = device_->OpenSharedHandle(reinterpret_cast<HANDLE>(produceHandle),
                                               IID_PPV_ARGS(&produceFence_));
        if (FAILED(hr) || !produceFence_) {
            OVERLAY_LOG_ONCE("OpenSharedHandle(produce fence) failed: 0x%08lX",
                             static_cast<unsigned long>(hr));
            return false;
        }
        openedProduceHandle_ = produceHandle;
        OVERLAY_LOG("opened host produce fence");
    }
    return true;
}

bool D3D12Renderer::EnsureSharedTexture(SharedState* state) {
    const uint64_t handle = state->sharedHandle;
    if (handle == 0) return false;
    if (sharedTexture_ && handle == openedHandle_) return true;

    // The previous texture may still be read by a submitted frame.
    if (sharedTexture_) WaitForIdle();
    ReleaseSharedTexture();

    HRESULT hr = device_->OpenSharedHandle(reinterpret_cast<HANDLE>(handle),
                                           IID_PPV_ARGS(&sharedTexture_));
    if (FAILED(hr) || !sharedTexture_) {
        // Cross-API sharing requires the host to have created the texture
        // without a keyed mutex; D3D12 refuses to open one that has it.
        OVERLAY_LOG_ONCE("OpenSharedHandle(texture 0x%llX) failed: 0x%08lX",
                         static_cast<unsigned long long>(handle), static_cast<unsigned long>(hr));
        return false;
    }

    D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
    heapDesc.NumDescriptors = 1;
    heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(device_->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&srvHeap_)))) {
        OVERLAY_LOG_ONCE("CreateDescriptorHeap(SRV) failed");
        ReleaseSharedTexture();
        return false;
    }

    const D3D12_RESOURCE_DESC desc = sharedTexture_->GetDesc();

    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = StripSrgb(desc.Format);
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    device_->CreateShaderResourceView(sharedTexture_, &srv,
                                      srvHeap_->GetCPUDescriptorHandleForHeapStart());

    openedHandle_ = handle;
    lastConsumedValue_ = 0;
    OVERLAY_LOG("opened shared texture %llux%u fmt=%d",
                static_cast<unsigned long long>(desc.Width), desc.Height,
                static_cast<int>(desc.Format));
    return true;
}

void D3D12Renderer::ReleaseSharedTexture() {
    SafeRelease(srvHeap_);
    SafeRelease(sharedTexture_);
    openedHandle_ = 0;
}

bool D3D12Renderer::CreatePipeline() {
    // One SRV in a descriptor table, plus a static sampler so no sampler heap
    // is needed.
    D3D12_DESCRIPTOR_RANGE range{};
    range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    range.NumDescriptors = 1;
    range.BaseShaderRegister = 0;
    range.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

    D3D12_ROOT_PARAMETER rootParam{};
    rootParam.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rootParam.DescriptorTable.NumDescriptorRanges = 1;
    rootParam.DescriptorTable.pDescriptorRanges = &range;
    rootParam.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    D3D12_STATIC_SAMPLER_DESC sampler{};
    sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;
    sampler.ShaderRegister = 0;
    sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    D3D12_ROOT_SIGNATURE_DESC rootDesc{};
    rootDesc.NumParameters = 1;
    rootDesc.pParameters = &rootParam;
    rootDesc.NumStaticSamplers = 1;
    rootDesc.pStaticSamplers = &sampler;
    rootDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;

    ID3DBlob* signature = nullptr;
    ID3DBlob* error = nullptr;
    HRESULT hr = D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1,
                                             &signature, &error);
    if (FAILED(hr)) {
        OVERLAY_LOG("D3D12SerializeRootSignature failed: %s",
                    error ? static_cast<const char*>(error->GetBufferPointer()) : "?");
        SafeRelease(error);
        return false;
    }
    SafeRelease(error);

    hr = device_->CreateRootSignature(0, signature->GetBufferPointer(), signature->GetBufferSize(),
                                      IID_PPV_ARGS(&rootSignature_));
    SafeRelease(signature);
    if (FAILED(hr)) {
        OVERLAY_LOG("CreateRootSignature failed: 0x%08lX", static_cast<unsigned long>(hr));
        return false;
    }

    // The shaders are kept so the pipeline state can be rebuilt if the game's
    // backbuffer format changes; a PSO is baked against one RTV format.
    hr = D3DCompile(kShaderSrc, sizeof(kShaderSrc) - 1, nullptr, nullptr, nullptr,
                    "VSMain", "vs_5_0", 0, 0, &vsBlob_, &error);
    if (FAILED(hr)) {
        OVERLAY_LOG("overlay VS compile failed: %s",
                    error ? static_cast<const char*>(error->GetBufferPointer()) : "?");
        SafeRelease(error);
        return false;
    }
    hr = D3DCompile(kShaderSrc, sizeof(kShaderSrc) - 1, nullptr, nullptr, nullptr,
                    "PSMain", "ps_5_0", 0, 0, &psBlob_, &error);
    if (FAILED(hr)) {
        OVERLAY_LOG("overlay PS compile failed: %s",
                    error ? static_cast<const char*>(error->GetBufferPointer()) : "?");
        SafeRelease(error);
        return false;
    }
    SafeRelease(error);

    D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
    heapDesc.NumDescriptors = kMaxBuffers;
    heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    if (FAILED(device_->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&rtvHeap_)))) {
        OVERLAY_LOG("CreateDescriptorHeap(RTV) failed");
        return false;
    }
    rtvSize_ = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

    if (FAILED(device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                               IID_PPV_ARGS(&allocators_[0])))) {
        OVERLAY_LOG("CreateCommandAllocator failed");
        return false;
    }

    hr = device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocators_[0],
                                    nullptr, IID_PPV_ARGS(&commandList_));
    if (FAILED(hr)) {
        OVERLAY_LOG("CreateCommandList failed: 0x%08lX", static_cast<unsigned long>(hr));
        return false;
    }
    commandList_->Close();

    if (FAILED(device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_)))) {
        OVERLAY_LOG("CreateFence failed");
        return false;
    }

    return true;
}

bool D3D12Renderer::EnsurePipelineState(DXGI_FORMAT format) {
    if (pipelineState_ && format == pipelineFormat_) return true;

    // The old PSO may be referenced by a list still in flight.
    if (pipelineState_) WaitForIdle();
    SafeRelease(pipelineState_);

    D3D12_GRAPHICS_PIPELINE_STATE_DESC pso{};
    pso.pRootSignature = rootSignature_;
    pso.VS = { vsBlob_->GetBufferPointer(), vsBlob_->GetBufferSize() };
    pso.PS = { psBlob_->GetBufferPointer(), psBlob_->GetBufferSize() };

    pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pso.RasterizerState.DepthClipEnable = TRUE;

    // Premultiplied alpha, matching the D3D11 path and the host's output.
    auto& rt = pso.BlendState.RenderTarget[0];
    rt.BlendEnable = TRUE;
    rt.SrcBlend = D3D12_BLEND_ONE;
    rt.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
    rt.BlendOp = D3D12_BLEND_OP_ADD;
    rt.SrcBlendAlpha = D3D12_BLEND_ONE;
    rt.DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
    rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;

    pso.DepthStencilState.DepthEnable = FALSE;
    pso.DepthStencilState.StencilEnable = FALSE;
    pso.SampleMask = UINT_MAX;
    pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso.NumRenderTargets = 1;
    pso.RTVFormats[0] = format;
    pso.SampleDesc.Count = 1;

    HRESULT hr = device_->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(&pipelineState_));
    if (FAILED(hr)) {
        OVERLAY_LOG_ONCE("CreateGraphicsPipelineState(fmt=%d) failed: 0x%08lX",
                         static_cast<int>(format), static_cast<unsigned long>(hr));
        return false;
    }
    pipelineFormat_ = format;
    OVERLAY_LOG("D3D12 pipeline built for backbuffer format %d", static_cast<int>(format));
    return true;
}

void D3D12Renderer::Render(IDXGISwapChain* swapChain, SharedState* state) {
    if (!state->visible) return;

    if (!EnsureFences(state)) return;
    if (!EnsureSharedTexture(state)) return;

    // Only draw a frame the host has finished writing. Polling the fence rather
    // than issuing queue->Wait keeps this strictly non-blocking: a GPU wait
    // would sit in the game's queue and delay the game's own work too.
    const uint64_t ready = state->produceFenceValue;
    if (ready == 0 || produceFence_->GetCompletedValue() < ready) {
        InterlockedIncrement(reinterpret_cast<volatile LONG*>(&state->mutexTimeoutCount));
        return;
    }

    // GetCurrentBackBufferIndex is on IDXGISwapChain3 and there is no other way
    // to know which buffer Present is about to use.
    IDXGISwapChain3* swapChain3 = nullptr;
    if (FAILED(swapChain->QueryInterface(IID_PPV_ARGS(&swapChain3))) || !swapChain3) {
        OVERLAY_LOG_ONCE("QI IDXGISwapChain3 failed");
        return;
    }
    const uint32_t index = swapChain3->GetCurrentBackBufferIndex();
    swapChain3->Release();
    if (index >= kMaxBuffers) return;

    // Never block the game's render thread. If the GPU has not finished with
    // this allocator yet, skip the overlay for one frame instead of waiting.
    if (fenceValues_[index] != 0 && fence_->GetCompletedValue() < fenceValues_[index]) {
        InterlockedIncrement(reinterpret_cast<volatile LONG*>(&state->mutexTimeoutCount));
        return;
    }
    if (!allocators_[index] &&
        FAILED(device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                               IID_PPV_ARGS(&allocators_[index])))) {
        OVERLAY_LOG_ONCE("CreateCommandAllocator(%u) failed", index);
        return;
    }

    // Borrowed for this frame only; see the class comment.
    ID3D12Resource* backBuffer = nullptr;
    if (FAILED(swapChain->GetBuffer(index, IID_PPV_ARGS(&backBuffer))) || !backBuffer) {
        OVERLAY_LOG_ONCE("GetBuffer(%u) failed", index);
        return;
    }
    const D3D12_RESOURCE_DESC desc = backBuffer->GetDesc();
    const DXGI_FORMAT format = StripSrgb(desc.Format);
    if (!EnsurePipelineState(format)) {
        backBuffer->Release();
        return;
    }

    D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvHeap_->GetCPUDescriptorHandleForHeapStart();
    rtv.ptr += static_cast<SIZE_T>(index) * rtvSize_;
    D3D12_RENDER_TARGET_VIEW_DESC rtvDesc{};
    rtvDesc.Format = format;
    rtvDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    device_->CreateRenderTargetView(backBuffer, &rtvDesc, rtv);

    if (FAILED(allocators_[index]->Reset()) ||
        FAILED(commandList_->Reset(allocators_[index], pipelineState_))) {
        backBuffer->Release();
        return;
    }

    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
    barrier.Transition.pResource = backBuffer;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    // The game has already transitioned back to PRESENT by the time Present is
    // called, so that is the state we inherit.
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    commandList_->ResourceBarrier(1, &barrier);

    commandList_->OMSetRenderTargets(1, &rtv, FALSE, nullptr);

    D3D12_VIEWPORT viewport{ 0.0f, 0.0f,
                             static_cast<float>(desc.Width), static_cast<float>(desc.Height),
                             0.0f, 1.0f };
    D3D12_RECT scissor{ 0, 0, static_cast<LONG>(desc.Width), static_cast<LONG>(desc.Height) };
    commandList_->RSSetViewports(1, &viewport);
    commandList_->RSSetScissorRects(1, &scissor);

    commandList_->SetGraphicsRootSignature(rootSignature_);
    ID3D12DescriptorHeap* heaps[] = { srvHeap_ };
    commandList_->SetDescriptorHeaps(1, heaps);
    commandList_->SetGraphicsRootDescriptorTable(0, srvHeap_->GetGPUDescriptorHandleForHeapStart());
    commandList_->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    commandList_->DrawInstanced(3, 1, 0, 0);

    // Hand the buffer back exactly as we found it, or Present fails.
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
    commandList_->ResourceBarrier(1, &barrier);

    const bool closed = SUCCEEDED(commandList_->Close());
    if (closed) {
        ID3D12CommandList* lists[] = { commandList_ };
        queue_->ExecuteCommandLists(1, lists);

        // Record when this allocator becomes reusable. Signalling on the game's
        // queue costs it nothing measurable and needs no CPU wait.
        fenceValues_[index] = ++fenceCounter_;
        queue_->Signal(fence_, fenceValues_[index]);

        // Tell the host the GPU has finished reading this frame, so it knows the
        // texture is free to overwrite.
        if (ready != lastConsumedValue_) {
            lastConsumedValue_ = ready;
            queue_->Signal(consumeFence_, ready);
        }
    }

    // The swapchain keeps the buffer alive while it is in use; the GPU work just
    // submitted precedes Present on the same queue, and a game must drain its
    // queue before releasing or resizing the swapchain.
    backBuffer->Release();

    if (closed) InterlockedIncrement(reinterpret_cast<volatile LONG*>(&state->drawCount));
}

void D3D12Renderer::WaitForIdle() {
    if (!fence_ || fenceCounter_ == 0) return;
    if (fence_->GetCompletedValue() >= fenceCounter_) return;

    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!event) return;
    if (SUCCEEDED(fence_->SetEventOnCompletion(fenceCounter_, event))) {
        WaitForSingleObject(event, 1000);
    }
    CloseHandle(event);
}

void D3D12Renderer::OnResizeBuffers() {
    // Nothing of the swapchain's is held, so there is nothing to release. Our
    // in-flight work must still finish before its buffers go away, and the
    // allocators' recorded fence values stay valid across the resize.
    WaitForIdle();
}

void D3D12Renderer::Shutdown() {
    WaitForIdle();

    ReleaseSharedTexture();
    SafeRelease(produceFence_);
    SafeRelease(consumeFence_);
    for (auto& allocator : allocators_) SafeRelease(allocator);
    for (auto& value : fenceValues_) value = 0;
    SafeRelease(commandList_);
    SafeRelease(fence_);
    fenceCounter_ = 0;
    SafeRelease(pipelineState_);
    pipelineFormat_ = DXGI_FORMAT_UNKNOWN;
    SafeRelease(vsBlob_);
    SafeRelease(psBlob_);
    SafeRelease(rootSignature_);
    SafeRelease(rtvHeap_);
    SafeRelease(queue_);
    SafeRelease(device_);
    boundSwapChain_ = nullptr;
    scannedSwapChain_ = nullptr;
    scannedCandidates_ = -1;
    openedProduceHandle_ = 0;
    lastConsumedValue_ = 0;
    initialized_ = false;
    pipelineFailed_ = false;
}

} // namespace overlay
