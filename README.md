# Performance Tweaks (Paladins 8.1)

An in-game panel for tuning Paladins 8.1. It lets you change the client's
graphics and engine settings live, while the game is running — every system
setting, texture group, config option, startup setting and content override the
client has. It comes with presets and saved profiles.

Press **F7** (or type `perf` in the console) to open it. The `scale` console
command does the same thing from the console.

## How to load it

It's a single DLL. Load `perftweaks.dll` however you already load things — a
plain `LoadLibrary`, or add it to your proxy DLL's load list. Nothing else is
needed; it sets itself up when it loads.

(If the Tempest runtime happens to be running in the game, it loads the mod
itself and perftweaks steps aside automatically.)

## No Lua version

Skipped. The upstream Lua modding API is awful to work with, so the DLL is the
only supported way to run this.

## Building

Needs Visual Studio 2022 with the x64 C++ tools.

```powershell
.\build.ps1
```

This produces `bin\perftweaks.dll`.

## Good to know

- Built for Paladins 8.1 (64-bit), client build `0x679BFE80`. It's tied to that
  build.
- The overlay relies on `d3dcompiler_4x.dll`, which the game already ships. If
  it is ever missing, the panel still works and only the overlay stops drawing.
- Meant for private community use; the game runs without anticheat in that
  setting.
