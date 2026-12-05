# Performance Tweaks (Paladins 8.1)

A live performance panel for the Paladins 8.1 client. It exposes every engine
system setting, texture group, config property, startup `.ini` key and content
override the client still has — editable in-game, with presets and saved
profiles — plus a `scale` console command that does the same from the console.

Press **F7** (or type `perf`) to open the panel.

## Two ways to ship it

The exact same mod code runs in either mode:

### 1. Standalone native DLL (one file, no runtime)

`perftweaks.dll` hosts itself. `LoadLibrary` it, inject it, or list it in the
d3d11 proxy's load list — nothing else is required. On load it:

- resolves the UE3 object model (signature scan, GNames/GObjects, reflection),
- installs a ProcessEvent detour as the game-thread pump,
- stands up its own Dear ImGui overlay,
- hooks `IDXGISwapChain::Present` (a single vtable-slot swap, no code patched, so
  other overlays' inline Present hooks keep working),
- then runs the mod through an internal `TempestApi` shim.

If the Tempest runtime is already in the process it initialises the mod the
normal way; the standalone host detects that and stands down.

### 2. Official Tempest Scripting mod (Lua)

`tempest/` is a pure-Lua port built only on the public upstream Tempest API,
packaged as a signed `.tempest`. Install it like any other Tempest mod.

## Layout

```
src/              native mod core (C++/WinAPI)
  *.cpp/.h        panel, scale command, backend, overrides, host
  standalone/     self-hosting layer (engine, detour, overlay, renderer, boot + shim)
tempest/          upstream Tempest Lua port (manifest + scripts)
mod/              packaged fork-runtime mod (manifest + lua loader + native/)
sdk/include/      tempest_api.h (native mod API)
third_party/imgui vendored Dear ImGui 1.89.2
build.ps1         builds mod/native/perftweaks.dll (MSVC x64)
deploy.ps1        copies the built mod into place
package-tempest.ps1  packs + signs the Tempest .tempest
```

## Build

Requires Visual Studio 2022 with the x64 C++ tools.

```powershell
.\build.ps1
```

Output: `mod\native\perftweaks.dll`. The standalone sources build with `/EHa`
and link `user32 d3d11 dxgi gdi32`.

## Notes

- Built against Paladins 8.1 Win64, client build `0x679BFE80`; signatures and
  RVAs are gated to that build.
- The overlay's shaders are compiled at load via `d3dcompiler_4x.dll` (shipped
  with the game). If it is ever missing, the panel logic still runs and only the
  overlay stops drawing.
- Private community use; the game runs without anticheat loaded in that context.
