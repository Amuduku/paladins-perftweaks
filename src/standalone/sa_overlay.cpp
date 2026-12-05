// The standalone overlay: this module's own Dear ImGui context, the frame build
// on the game thread (input fed, on_draw callbacks run, the draw data deep-copied
// for Present) and the game window's WndProc subclass. Same split as the Tempest
// runtime's overlay: Present never touches ImGui.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include "sa.h"

#include <imgui.h>
#include <imgui_internal.h>

#include <windows.h>

#include <atomic>
#include <bitset>
#include <mutex>
#include <vector>

static_assert(sizeof(ImDrawIdx) == 2, "the renderer draws 16-bit indices");

namespace sa {
namespace {

// The runtime's look: the atlas font is rasterised at 32 px and drawn at 13 px.
constexpr float kBaseFontPx = 13.0f;
constexpr float kAtlasFontPx = 32.0f;

ImGuiContext* g_ctx = nullptr;
Atlas g_atlas;
LARGE_INTEGER g_freq{};
LARGE_INTEGER g_last{};
bool g_in_draw = false;

std::atomic<bool> g_ready{false};
std::atomic<bool> g_frame_due{false};
std::atomic<uint32_t> g_bb_w{0}, g_bb_h{0};
std::atomic<bool> g_capturing{false};
std::atomic<bool> g_want_keyboard{false};
std::atomic<bool> g_want_text{false};

std::mutex g_frame_mu;
std::shared_ptr<const Frame> g_frame;

// ---- input queue (window thread -> game thread) -----------------------------
enum class Ev { Move, Button, Wheel, Char, Key };
struct Event {
    Ev type;
    float x, y;
    int code;
    bool down;
};
std::mutex g_input_mu;
std::vector<Event> g_input;

void push(const Event& e)
{
    std::lock_guard<std::mutex> lock(g_input_mu);
    if (g_input.size() < 4096)
        g_input.push_back(e);
}

HWND g_hwnd = nullptr;
WNDPROC g_prev = nullptr;
// Downs that were swallowed: their ups are swallowed too (and only those).
std::bitset<0x200> g_swallowed;

ImGuiKey map_vk(int vk)
{
    if (vk >= '0' && vk <= '9')
        return static_cast<ImGuiKey>(ImGuiKey_0 + (vk - '0'));
    if (vk >= 'A' && vk <= 'Z')
        return static_cast<ImGuiKey>(ImGuiKey_A + (vk - 'A'));
    if (vk >= VK_F1 && vk <= VK_F12)
        return static_cast<ImGuiKey>(ImGuiKey_F1 + (vk - VK_F1));
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9)
        return static_cast<ImGuiKey>(ImGuiKey_Keypad0 + (vk - VK_NUMPAD0));
    switch (vk) {
    case VK_TAB: return ImGuiKey_Tab;
    case VK_LEFT: return ImGuiKey_LeftArrow;
    case VK_RIGHT: return ImGuiKey_RightArrow;
    case VK_UP: return ImGuiKey_UpArrow;
    case VK_DOWN: return ImGuiKey_DownArrow;
    case VK_PRIOR: return ImGuiKey_PageUp;
    case VK_NEXT: return ImGuiKey_PageDown;
    case VK_HOME: return ImGuiKey_Home;
    case VK_END: return ImGuiKey_End;
    case VK_INSERT: return ImGuiKey_Insert;
    case VK_DELETE: return ImGuiKey_Delete;
    case VK_BACK: return ImGuiKey_Backspace;
    case VK_SPACE: return ImGuiKey_Space;
    case VK_RETURN: return ImGuiKey_Enter;
    case VK_ESCAPE: return ImGuiKey_Escape;
    case VK_OEM_7: return ImGuiKey_Apostrophe;
    case VK_OEM_COMMA: return ImGuiKey_Comma;
    case VK_OEM_MINUS: return ImGuiKey_Minus;
    case VK_OEM_PERIOD: return ImGuiKey_Period;
    case VK_OEM_2: return ImGuiKey_Slash;
    case VK_OEM_1: return ImGuiKey_Semicolon;
    case VK_OEM_PLUS: return ImGuiKey_Equal;
    case VK_OEM_4: return ImGuiKey_LeftBracket;
    case VK_OEM_5: return ImGuiKey_Backslash;
    case VK_OEM_6: return ImGuiKey_RightBracket;
    case VK_OEM_3: return ImGuiKey_GraveAccent;
    case VK_DECIMAL: return ImGuiKey_KeypadDecimal;
    case VK_DIVIDE: return ImGuiKey_KeypadDivide;
    case VK_MULTIPLY: return ImGuiKey_KeypadMultiply;
    case VK_SUBTRACT: return ImGuiKey_KeypadSubtract;
    case VK_ADD: return ImGuiKey_KeypadAdd;
    case VK_CONTROL: case VK_LCONTROL: return ImGuiKey_LeftCtrl;
    case VK_RCONTROL: return ImGuiKey_RightCtrl;
    case VK_SHIFT: case VK_LSHIFT: return ImGuiKey_LeftShift;
    case VK_RSHIFT: return ImGuiKey_RightShift;
    case VK_MENU: case VK_LMENU: return ImGuiKey_LeftAlt;
    case VK_RMENU: return ImGuiKey_RightAlt;
    default: return ImGuiKey_None;
    }
}

ImGuiKey modifier_of(int vk)
{
    switch (vk) {
    case VK_CONTROL: case VK_LCONTROL: case VK_RCONTROL: return ImGuiMod_Ctrl;
    case VK_SHIFT: case VK_LSHIFT: case VK_RSHIFT: return ImGuiMod_Shift;
    case VK_MENU: case VK_LMENU: case VK_RMENU: return ImGuiMod_Alt;
    default: return ImGuiKey_None;
    }
}

// Client coordinates to back-buffer coordinates (a scaled fullscreen client).
void to_buffer(HWND h, LPARAM lp, float& x, float& y)
{
    x = static_cast<float>(static_cast<short>(LOWORD(lp)));
    y = static_cast<float>(static_cast<short>(HIWORD(lp)));
    RECT r;
    const uint32_t bw = g_bb_w.load(std::memory_order_relaxed);
    const uint32_t bh = g_bb_h.load(std::memory_order_relaxed);
    if (bw && bh && GetClientRect(h, &r) && r.right > 0 && r.bottom > 0) {
        x *= static_cast<float>(bw) / static_cast<float>(r.right);
        y *= static_cast<float>(bh) / static_cast<float>(r.bottom);
    }
}

bool mark_down(uint32_t code, bool swallow)
{
    if (code < g_swallowed.size())
        g_swallowed.set(code, swallow);
    return swallow;
}

bool take_up(uint32_t code)
{
    if (code >= g_swallowed.size())
        return false;
    const bool was = g_swallowed.test(code);
    g_swallowed.reset(code);
    return was;
}

// Feeds ImGui and says whether the game must not see the message: mouse while
// capturing, keyboard while ImGui wants it, characters while text is edited.
bool overlay_input(HWND h, UINT msg, WPARAM wp, LPARAM lp, bool& is_key)
{
    is_key = false;
    const bool capturing = g_capturing.load(std::memory_order_relaxed);
    float x = 0, y = 0;
    switch (msg) {
    case WM_MOUSEMOVE:
        to_buffer(h, lp, x, y);
        push({Ev::Move, x, y, 0, false});
        return capturing;
    case WM_LBUTTONDOWN: case WM_LBUTTONUP: case WM_RBUTTONDOWN: case WM_RBUTTONUP:
    case WM_MBUTTONDOWN: case WM_MBUTTONUP: case WM_XBUTTONDOWN: case WM_XBUTTONUP:
    case WM_LBUTTONDBLCLK: case WM_RBUTTONDBLCLK: case WM_MBUTTONDBLCLK: case WM_XBUTTONDBLCLK: {
        to_buffer(h, lp, x, y);
        push({Ev::Move, x, y, 0, false});
        int button = 0;
        bool down = true;
        switch (msg) {
        case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: button = 0; break;
        case WM_LBUTTONUP: button = 0; down = false; break;
        case WM_RBUTTONDOWN: case WM_RBUTTONDBLCLK: button = 1; break;
        case WM_RBUTTONUP: button = 1; down = false; break;
        case WM_MBUTTONDOWN: case WM_MBUTTONDBLCLK: button = 2; break;
        case WM_MBUTTONUP: button = 2; down = false; break;
        default:
            button = GET_XBUTTON_WPARAM(wp) == XBUTTON2 ? 4 : 3;
            down = msg != WM_XBUTTONUP;
            break;
        }
        push({Ev::Button, 0, 0, button, down});
        const uint32_t code = 0x100 + static_cast<uint32_t>(button);
        return down ? mark_down(code, capturing) : take_up(code);
    }
    case WM_MOUSEWHEEL:
        push({Ev::Wheel, 0, static_cast<float>(GET_WHEEL_DELTA_WPARAM(wp)) / WHEEL_DELTA, 0, false});
        return capturing;
    case WM_CHAR:
        push({Ev::Char, 0, 0, static_cast<int>(wp), false});
        return g_want_text.load(std::memory_order_relaxed);
    case WM_KEYDOWN: case WM_SYSKEYDOWN: {
        is_key = true;
        const int vk = static_cast<int>(wp & 0xFFFF);
        push({Ev::Key, 0, 0, vk, true});
        return mark_down(static_cast<uint32_t>(vk) & 0xFF, g_want_keyboard.load(std::memory_order_relaxed));
    }
    case WM_KEYUP: case WM_SYSKEYUP: {
        is_key = true;
        const int vk = static_cast<int>(wp & 0xFFFF);
        push({Ev::Key, 0, 0, vk, false});
        return take_up(static_cast<uint32_t>(vk) & 0xFF);
    }
    default:
        return false;
    }
}

LRESULT CALLBACK wndproc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    if (g_ready.load(std::memory_order_acquire)) {
        bool is_key = false;
        bool swallow = false;
        try {
            swallow = overlay_input(h, msg, wp, lp, is_key);
            if (is_key && !swallow) {
                const bool down = msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN;
                const bool repeat = down && ((lp >> 30) & 1) != 0;
                const uint32_t vk = static_cast<uint32_t>(wp & 0xFF);
                if (run_key_bindings(vk, down, repeat) && down)
                    swallow = mark_down(vk, true);
            }
        } catch (...) {
            swallow = false;
        }
        if (swallow)
            return 0;
    }
    return CallWindowProcW(g_prev, h, msg, wp, lp);
}

void copy_frame(const ImDrawData* dd, Frame& f)
{
    f.display_pos[0] = dd->DisplayPos.x;
    f.display_pos[1] = dd->DisplayPos.y;
    f.display_size[0] = dd->DisplaySize.x;
    f.display_size[1] = dd->DisplaySize.y;
    f.lists.resize(static_cast<size_t>(dd->CmdListsCount));
    for (int i = 0; i < dd->CmdListsCount; ++i) {
        const ImDrawList* src = dd->CmdLists[i];
        DrawList& dst = f.lists[static_cast<size_t>(i)];
        const auto* vb = reinterpret_cast<const uint8_t*>(src->VtxBuffer.Data);
        dst.vtx.assign(vb, vb + static_cast<size_t>(src->VtxBuffer.Size) * sizeof(ImDrawVert));
        dst.idx.assign(src->IdxBuffer.Data, src->IdxBuffer.Data + src->IdxBuffer.Size);
        for (const ImDrawCmd& c : src->CmdBuffer) {
            if (c.UserCallback || c.ElemCount == 0)
                continue;
            dst.cmds.push_back({{c.ClipRect.x, c.ClipRect.y, c.ClipRect.z, c.ClipRect.w}, c.ElemCount, c.IdxOffset,
                                c.VtxOffset});
        }
        f.total_vtx += static_cast<size_t>(src->VtxBuffer.Size);
        f.total_idx += static_cast<size_t>(src->IdxBuffer.Size);
    }
}

// Ends whatever a callback left open (it recovers itself; this is the backstop).
void close_open_windows()
{
    ImGuiContext& g = *g_ctx;
    for (int i = 0; i < 32 && g.CurrentWindowStack.Size > 1; ++i)
        ImGui::End();
}

} // namespace

const Atlas& atlas()
{
    return g_atlas;
}

void* imgui_context()
{
    return g_ctx;
}

bool overlay_init(std::string* why)
{
    if (g_ctx)
        return true;
    IMGUI_CHECKVERSION();
    g_ctx = ImGui::CreateContext();
    if (!g_ctx) {
        *why = "ImGui::CreateContext failed";
        return false;
    }
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    io.FontGlobalScale = kBaseFontPx / kAtlasFontPx;
    ImFontConfig cfg;
    cfg.SizePixels = kAtlasFontPx;
    io.Fonts->AddFontDefault(&cfg);
    unsigned char* px = nullptr;
    int w = 0, h = 0;
    io.Fonts->GetTexDataAsRGBA32(&px, &w, &h);
    if (!px || w <= 0 || h <= 0) {
        *why = "font atlas build failed";
        return false;
    }
    g_atlas.w = w;
    g_atlas.h = h;
    g_atlas.pixels.assign(px, px + static_cast<size_t>(w) * static_cast<size_t>(h) * 4);
    io.Fonts->SetTexID(reinterpret_cast<ImTextureID>(static_cast<intptr_t>(1)));
    io.Fonts->ClearTexData();
    QueryPerformanceFrequency(&g_freq);
    ImGui::SetCurrentContext(nullptr);
    return true;
}

bool window_attach(void* hwnd, std::string* why)
{
    g_hwnd = static_cast<HWND>(hwnd);
    SetLastError(0);
    const LONG_PTR prev = SetWindowLongPtrW(g_hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&wndproc));
    if (!prev && GetLastError()) {
        *why = "SetWindowLongPtrW failed (" + std::to_string(GetLastError()) + ")";
        return false;
    }
    g_prev = reinterpret_cast<WNDPROC>(prev);
    g_ready.store(true, std::memory_order_release);
    return true;
}

void* game_window()
{
    return g_hwnd;
}

void set_backbuffer_size(uint32_t w, uint32_t h)
{
    g_bb_w.store(w, std::memory_order_relaxed);
    g_bb_h.store(h, std::memory_order_relaxed);
}

std::shared_ptr<const Frame> frame_take()
{
    g_frame_due.store(true, std::memory_order_release);
    std::lock_guard<std::mutex> lock(g_frame_mu);
    return g_frame;
}

void overlay_build()
{
    if (!g_ctx || !g_frame_due.load(std::memory_order_acquire))
        return;
    const uint32_t bw = g_bb_w.load(std::memory_order_relaxed);
    const uint32_t bh = g_bb_h.load(std::memory_order_relaxed);
    if (!bw || !bh)
        return;
    ImGui::SetCurrentContext(g_ctx);
    ImGuiIO& io = ImGui::GetIO();
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    float dt = 1.0f / 60.0f;
    if (g_last.QuadPart && g_freq.QuadPart)
        dt = static_cast<float>(static_cast<double>(now.QuadPart - g_last.QuadPart) / static_cast<double>(g_freq.QuadPart));
    g_last = now;
    io.DeltaTime = dt < 1e-4f ? 1e-4f : (dt > 0.25f ? 0.25f : dt);
    io.DisplaySize = ImVec2(static_cast<float>(bw), static_cast<float>(bh));
    io.MouseDrawCursor = g_capturing.load(std::memory_order_relaxed);

    std::vector<Event> events;
    {
        std::lock_guard<std::mutex> lock(g_input_mu);
        events.swap(g_input);
    }
    // Mouse first: ImGui's input trickling would hold back a move queued after a key.
    for (const Event& e : events) {
        if (e.type == Ev::Move)
            io.AddMousePosEvent(e.x, e.y);
        else if (e.type == Ev::Button)
            io.AddMouseButtonEvent(e.code, e.down);
        else if (e.type == Ev::Wheel)
            io.AddMouseWheelEvent(0.0f, e.y);
    }
    for (const Event& e : events) {
        if (e.type == Ev::Char && e.code > 0)
            io.AddInputCharacter(static_cast<unsigned int>(e.code));
        else if (e.type == Ev::Key) {
            const ImGuiKey k = map_vk(e.code);
            if (k != ImGuiKey_None)
                io.AddKeyEvent(k, e.down);
            const ImGuiKey m = modifier_of(e.code);
            if (m != ImGuiKey_None)
                io.AddKeyEvent(m, e.down);
        }
    }

    ImGui::NewFrame();
    g_in_draw = true;
    run_draw_callbacks(); // re-binds g_ctx after each callback
    g_in_draw = false;
    ImGui::SetCurrentContext(g_ctx);
    close_open_windows();
    ImGui::Render();

    auto frame = std::make_shared<Frame>();
    copy_frame(ImGui::GetDrawData(), *frame);
    {
        std::lock_guard<std::mutex> lock(g_frame_mu);
        g_frame = std::move(frame);
    }
    g_want_keyboard.store(io.WantCaptureKeyboard, std::memory_order_relaxed);
    g_want_text.store(io.WantTextInput, std::memory_order_relaxed);
    ImGui::SetCurrentContext(nullptr);
    // The Lua half of the mod holds ui.capture while menu_open() is true.
    g_capturing.store(menu_open(), std::memory_order_relaxed);
    g_frame_due.store(false, std::memory_order_release);
}

void draw_line(float x1, float y1, float x2, float y2, uint32_t col, float thickness)
{
    if (g_in_draw)
        ImGui::GetForegroundDrawList()->AddLine(ImVec2(x1, y1), ImVec2(x2, y2), col, thickness);
}

void draw_rect(float x1, float y1, float x2, float y2, uint32_t col, float thickness)
{
    if (g_in_draw)
        ImGui::GetForegroundDrawList()->AddRect(ImVec2(x1, y1), ImVec2(x2, y2), col, 0.0f, 0, thickness);
}

void draw_rect_filled(float x1, float y1, float x2, float y2, uint32_t col)
{
    if (g_in_draw)
        ImGui::GetForegroundDrawList()->AddRectFilled(ImVec2(x1, y1), ImVec2(x2, y2), col);
}

void draw_circle(float x, float y, float radius, uint32_t col, float thickness)
{
    if (g_in_draw)
        ImGui::GetForegroundDrawList()->AddCircle(ImVec2(x, y), radius, col, 0, thickness);
}

void draw_text(float x, float y, uint32_t col, const char* text)
{
    if (g_in_draw && text)
        ImGui::GetForegroundDrawList()->AddText(ImVec2(x, y), col, text);
}

void screen_size(float* w, float* h)
{
    if (w)
        *w = static_cast<float>(g_bb_w.load(std::memory_order_relaxed));
    if (h)
        *h = static_cast<float>(g_bb_h.load(std::memory_order_relaxed));
}

} // namespace sa
