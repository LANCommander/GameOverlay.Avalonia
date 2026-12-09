#pragma once

namespace overlay {

// Arms the Direct3D 8 present hooks by hooking IDirect3D8::CreateDevice; the
// present hooks themselves are installed from the real device the game creates.
// Like the D3D9, OpenGL and Vulkan installers this is self-contained and
// best-effort: it returns false (harmlessly) until d3d8.dll is loaded, so a
// non-D3D8 game is never affected and the LoadLibrary hook retries once the
// runtime appears.
//
// `mayBeRunning`: the payload arrived in a game that is already up, so its
// device may predate the CreateDevice hook. A throwaway probe device is then
// created to reach the present hooks.
bool InstallD3D8Hooks(bool mayBeRunning);
void RemoveD3D8Hooks();

} // namespace overlay
