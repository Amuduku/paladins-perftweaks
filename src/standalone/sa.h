// Standalone host: when perftweaks.dll is loaded without the Tempest runtime
// (injected, or listed in d3d11-proxy.txt), it hosts itself. sa_main fills a
// TempestApi of its own and hands it to tempest_mod_init, so the mod code is the
// same in both modes:
//   sa_engine   UE3 object model (signature scan, GNames/GObjects, reflection)
//   sa_detour   the ProcessEvent inline detour: game-thread pump and frame build
//   sa_overlay  ImGui context, frame build, draw-data copy, WndProc input
//   sa_render   IDXGISwapChain::Present vtable hook and the D3D11 renderer
#pragma once

#include <tempest_api.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace sa {

// ------------------------------------------------------------------ sa_main
void log(const char* fmt, ...);
// True once boot decided to host (no Tempest runtime in the process).
bool active();
// Game thread, outermost ProcessEvent: mod init on the first call, then queued jobs.
void pump();
// Game thread, inside a frame build: every on_draw callback, guarded.
void run_draw_callbacks();
// Any registered Lua function "menu_open" returns true (the Lua side of the mod
// holds ui.capture exactly then).
bool menu_open();
// Window thread: key bindings for one key message. True = swallow.
bool run_key_bindings(uint32_t vk, bool down, bool repeat);

// ---------------------------------------------------------------- sa_engine
struct Refs {
    uintptr_t gnames = 0;
    uintptr_t gobjects = 0;
    uintptr_t keys = 0;
    uintptr_t gengine = 0;
    uintptr_t process_event = 0;
    uint32_t mask = 0;
};
const Refs& refs();
// Resolves the signatures (once) and validates the tables. False with the reason.
bool engine_resolve(std::string* why);
bool engine_validate(std::string* why);
// Thread id of the earliest-created thread (the game thread on UE3).
uint32_t main_thread_id();

void* find_object(const char* full_name);
void* find_class(const char* path);
void* engine();
void* local_player();
size_t object_name(void* obj, char* buf, size_t cap);
int field(void* class_or_object, const char* name, TempestField* out);
int call(void* obj, const char* function, void* params);
size_t object_count();
void* object_at(size_t index);
void* class_of(void* obj);
void* outer_of(void* obj);
int is_a(void* obj, void* cls);
size_t leaf_name(void* obj, char* buf, size_t cap);
int32_t name_index(const char* text);
size_t name_text(int32_t index, char* buf, size_t cap);
void* find_function(void* class_or_object, const char* name);
int call_function(void* obj, void* ufunction, void* params);

// ---------------------------------------------------------------- sa_detour
// Installs the ProcessEvent detour. False with the reason.
bool detour_install(std::string* why);
// The original ProcessEvent (trampoline once hooked, else the function itself).
using ProcessEventFn = void(__fastcall*)(void* self, void* fn, void* params, void* result);
ProcessEventFn process_event_original();

// --------------------------------------------------------------- sa_overlay
bool overlay_init(std::string* why); // ImGui context + font atlas
bool window_attach(void* hwnd, std::string* why);
void* game_window();
// Game thread: builds one frame when Present took the previous one.
void overlay_build();
// Inside on_draw only (the context is current then).
void draw_line(float x1, float y1, float x2, float y2, uint32_t col, float thickness);
void draw_rect(float x1, float y1, float x2, float y2, uint32_t col, float thickness);
void draw_rect_filled(float x1, float y1, float x2, float y2, uint32_t col);
void draw_circle(float x, float y, float radius, uint32_t col, float thickness);
void draw_text(float x, float y, uint32_t col, const char* text);
void screen_size(float* w, float* h);
void* imgui_context();

struct DrawCmd {
    float clip[4]; // x1 y1 x2 y2, display space
    uint32_t elem_count;
    uint32_t idx_offset;
    uint32_t vtx_offset;
};
struct DrawList {
    std::vector<uint8_t> vtx; // ImDrawVert bytes
    std::vector<uint16_t> idx;
    std::vector<DrawCmd> cmds;
};
// A deep copy of one ImDrawData: built on the game thread, rendered in Present.
struct Frame {
    float display_pos[2] = {};
    float display_size[2] = {};
    std::vector<DrawList> lists;
    size_t total_vtx = 0;
    size_t total_idx = 0;
};
// The font atlas, RGBA32, uploaded once per renderer.
struct Atlas {
    int w = 0;
    int h = 0;
    std::vector<uint8_t> pixels;
};
const Atlas& atlas();

// Present: the latest built frame (null before the first), and marks the next
// build due. Also records the back-buffer size the next build uses.
std::shared_ptr<const Frame> frame_take();
void set_backbuffer_size(uint32_t w, uint32_t h);

// ---------------------------------------------------------------- sa_render
bool present_hook_install(void* hwnd, std::string* why);

} // namespace sa
