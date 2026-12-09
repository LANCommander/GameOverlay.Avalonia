#pragma once

#include <cstddef>

struct ID3D12CommandQueue;

namespace overlay {

struct SharedState;

// The command queue a D3D12 swapchain was created on, as recorded by the DXGI
// factory hooks, with a reference added for the caller. Null if the swapchain
// predates the hooks or is not a D3D12 swapchain.
ID3D12CommandQueue* LookupSwapChainQueue(const void* swapChain);

// For a swapchain created before the payload arrived: the one DIRECT queue
// caught in ExecuteCommandLists that the swapchain object references, with a
// reference added. Null if none (or more than one) is found. `how` receives a
// description of where it was found, for the log.
ID3D12CommandQueue* FindReferencedQueue(const void* swapChain, char* how, size_t howSize);

// How many DIRECT queues ExecuteCommandLists has caught so far.
int QueueCandidateCount();

// Whether the game already shows a window: true when the payload was attached
// to a running game, false when it was loaded before the game's code ran. The
// D3D8/D3D9 hooks use it to decide whether the game's device may already exist,
// so that creating a probe device to find the vtable is the only way in.
bool ProcessHasVisibleWindow();

// Whether the host is still bumping its heartbeat. Shared by the DXGI and
// Vulkan present paths so both stop compositing on a dead host, and both
// release input capture rather than leaving the game deaf.
bool HostIsAlive(const SharedState* state);

// Installs trampoline hooks on the DXGI present path. Safe to call once, from
// a worker thread (never under the loader lock).
bool InstallHooks();

// Removes the hooks and tears down the renderer. After this returns, no
// overlay code is reachable from the game's render thread.
void RemoveHooks();

} // namespace overlay
