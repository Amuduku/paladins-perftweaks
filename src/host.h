// The ImGui host: binds the runtime's context, checks its layout once, and draws
// the Performance window under fault guards. Game thread (on_draw) only.
#pragma once

void host_draw();
void host_shutdown();
// The window is open and the panel is usable (drives ui.capture in Lua).
bool host_menu_open();
