#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include "host.h"

#include "api.h"
#include "perf_panel.h"

#include <imgui.h>
#include <imgui_internal.h>

#include <windows.h>

#include <cstdio>
#include <cstring>
#include <exception>
#include <string>

// The runtime's imgui-sys is built with IMGUI_USE_WCHAR32; a 2-byte ImWchar
// here would write past its text buffers.
static_assert(sizeof(ImWchar) == 4, "perftweaks needs IMGUI_USE_WCHAR32");

namespace {

constexpr const char* kImguiVersion = "1.89.2";

enum class State { Pending, On, Off };
State g_state = State::Pending;

// The first failed IM_ASSERT since the last reset (perf_imgui_assert).
bool g_assert_hit = false;
char g_assert_expr[160] = {};
int g_assert_logged = 0;
constexpr int kAssertLogMax = 8;

void turn_off(const std::string& why)
{
    g_state = State::Off;
    g_perf_open.store(false, std::memory_order_release);
    logf("panel off: %s", why.c_str());
}

// Never allocate into the runtime's context with this module's own malloc.
bool bind(void* ctx)
{
    void* alloc = nullptr;
    void* free_fn = nullptr;
    void* user = nullptr;
    g_api->imgui_allocators(&alloc, &free_fn, &user);
    if (!alloc || !free_fn)
        return false;
    ImGui::SetAllocatorFunctions(reinterpret_cast<ImGuiMemAllocFunc>(alloc), reinterpret_cast<ImGuiMemFreeFunc>(free_fn),
                                 user);
    ImGui::SetCurrentContext(static_cast<ImGuiContext*>(ctx));
    return true;
}

void unbind()
{
    ImGui::SetCurrentContext(nullptr);
}

struct CheckCtx {
    bool ok;
    bool threw;
    const char* at;
    const char* failed;
};

// Reads through this module's view of ImGuiContext / IO / Style / Font at
// offsets spread over each struct: a layout differing from the runtime's
// (ImWchar size, config, docking) breaks at least one check.
void check_layout(void* p)
{
    auto* c = static_cast<CheckCtx*>(p);
    try {
        c->at = "DebugCheckVersionAndDataLayout";
        if (!ImGui::DebugCheckVersionAndDataLayout(IMGUI_VERSION, sizeof(ImGuiIO), sizeof(ImGuiStyle), sizeof(ImVec2),
                                                   sizeof(ImVec4), sizeof(ImDrawVert), sizeof(ImDrawIdx))) {
            c->failed = c->at;
            return;
        }
        const ImGuiContext& g = *ImGui::GetCurrentContext();
        struct Check {
            const char* name;
            bool (*holds)(const ImGuiContext&);
        };
        static const Check checks[] = {
            {"Initialized && WithinFrameScope", [](const ImGuiContext& x) { return x.Initialized && x.WithinFrameScope; }},
            {"CurrentWindowStack.Size == 1 && CurrentWindow->IsFallbackWindow",
             [](const ImGuiContext& x) {
                 return x.CurrentWindowStack.Size == 1 && x.CurrentWindow && x.CurrentWindow->IsFallbackWindow;
             }},
            {"Font->ContainerAtlas == IO.Fonts && IO.Fonts->Fonts.Size > 0",
             [](const ImGuiContext& x) {
                 return x.Font && x.IO.Fonts && x.Font->ContainerAtlas == x.IO.Fonts && x.IO.Fonts->Fonts.Size > 0;
             }},
            {"FontSize > 0 && Font->Scale > 0", [](const ImGuiContext& x) { return x.FontSize > 0.0f && x.Font->Scale > 0.0f; }},
            {"Font->FallbackGlyph in Glyphs && FindGlyphNoFallback(FallbackChar) == FallbackGlyph",
             [](const ImGuiContext& x) {
                 const ImFont& f = *x.Font;
                 const ImFontGlyph* fg = f.FallbackGlyph;
                 return fg && f.Glyphs.Data && f.Glyphs.Size > 0 && fg >= f.Glyphs.Data &&
                        fg < f.Glyphs.Data + f.Glyphs.Size && f.FindGlyphNoFallback(f.FallbackChar) == fg;
             }},
            {"IO.DeltaTime > 0", [](const ImGuiContext& x) { return x.IO.DeltaTime > 0.0f; }},
            {"IO.DisplaySize.x > 0", [](const ImGuiContext& x) { return x.IO.DisplaySize.x > 0.0f; }},
            {"0 < Style.Alpha <= 1", [](const ImGuiContext& x) { return x.Style.Alpha > 0.0f && x.Style.Alpha <= 1.0f; }},
        };
        for (const Check& k : checks) {
            c->at = k.name;
            if (!k.holds(g)) {
                c->failed = k.name;
                return;
            }
        }
        c->ok = true;
    } catch (...) {
        c->threw = true;
    }
}

struct Frame {
    bool faulted;
    uint32_t code;
    bool threw;
    char what[128];
};

void content_thunk(void* p)
{
    auto* f = static_cast<Frame*>(p);
    try {
        perf_content();
    } catch (const std::exception& e) {
        f->threw = true;
        std::snprintf(f->what, sizeof f->what, "%s", e.what());
    } catch (...) {
        f->threw = true;
        std::snprintf(f->what, sizeof f->what, "%s", "unknown");
    }
}

// Pops what the window's content left on ImGui's stacks back to the sizes
// saved at its Begin, so End()'s stack comparison holds. Every loop is bounded.
void unwind_stacks(int tab_base)
{
    ImGuiContext& g = *ImGui::GetCurrentContext();
    ImGuiWindow* w = g.CurrentWindow;
    if (!w || g.CurrentWindowStack.Size < 1)
        return;
    const ImGuiStackSizes s = g.CurrentWindowStack.back().StackSizesOnBegin;
    constexpr int kMax = 64;
    for (int i = 0; i < 8 && g.CurrentTable && (g.CurrentTable->OuterWindow == w || g.CurrentTable->InnerWindow == w); ++i)
        ImGui::EndTable();
    if (tab_base >= 0)
        for (int i = 0; i < 8 && g.CurrentTabBar && g.CurrentTabBarStack.Size > tab_base && !w->SkipItems; ++i)
            ImGui::EndTabBar();
    for (int i = 0; i < kMax && w->DC.TreeDepth > 0; ++i)
        ImGui::TreePop();
    for (int i = 0; i < kMax && g.GroupStack.Size > s.SizeOfGroupStack; ++i)
        ImGui::EndGroup();
    for (int i = 0; i < kMax && w->IDStack.Size > s.SizeOfIDStack && w->IDStack.Size > 1; ++i)
        ImGui::PopID();
    for (int i = 0; i < kMax && w->IDStack.Size < s.SizeOfIDStack; ++i)
        w->IDStack.push_back(w->IDStack.Size > 0 ? w->IDStack.back() : w->ID);
    for (int i = 0; i < kMax && g.DisabledStackSize > s.SizeOfDisabledStack; ++i)
        ImGui::EndDisabled();
    for (int i = 0; i < kMax && g.ColorStack.Size > s.SizeOfColorStack; ++i)
        ImGui::PopStyleColor();
    for (int i = 0; i < kMax && g.ItemFlagsStack.Size > s.SizeOfItemFlagsStack; ++i)
        ImGui::PopItemFlag();
    for (int i = 0; i < kMax && g.StyleVarStack.Size > s.SizeOfStyleVarStack; ++i)
        ImGui::PopStyleVar();
    for (int i = 0; i < kMax && g.FontStack.Size > s.SizeOfFontStack; ++i)
        ImGui::PopFont();
    // Begin pushed the window's own focus scope after saving the sizes; End pops it
    for (int i = 0; i < kMax && g.FocusScopeStack.Size > s.SizeOfFocusScopeStack + 1; ++i)
        ImGui::PopFocusScope();
}

// After a fault, a throw or a failed IM_ASSERT inside the window: ends every
// window (child) above it, each unwound first, then unwinds the window itself.
void recover(int depth, int tab_base)
{
    ImGuiContext& g = *ImGui::GetCurrentContext();
    for (int i = 0; i < 16 && g.CurrentWindowStack.Size > depth && g.CurrentWindow; ++i) {
        unwind_stacks(-1);
        if (g.CurrentWindow->Flags & ImGuiWindowFlags_ChildWindow)
            ImGui::EndChild();
        else
            ImGui::End();
    }
    if (g.CurrentWindowStack.Size == depth)
        unwind_stacks(tab_base);
}

// The only Begin/End pair, no return between them.
void draw_window(void* p)
{
    auto* f = static_cast<Frame*>(p);
    ImGui::SetNextWindowPos(ImVec2(480.0f, 20.0f), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize(ImVec2(720.0f, 640.0f), ImGuiCond_FirstUseEver);
    bool open = true;
    const bool visible = ImGui::Begin("Performance###perftweaks", &open, ImGuiWindowFlags_NoCollapse);
    const int depth = ImGui::GetCurrentContext()->CurrentWindowStack.Size;
    const int tab_base = ImGui::GetCurrentContext()->CurrentTabBarStack.Size;
    if (visible) {
        uint32_t code = 0;
        if (!seh_call(content_thunk, f, &code)) {
            f->faulted = true;
            f->code = code;
        }
    }
    if (f->faulted || f->threw || g_assert_hit)
        recover(depth, tab_base);
    ImGui::End();
    if (!open)
        g_perf_open.store(false, std::memory_order_release);
}

bool host_init()
{
    const char* v = g_api->imgui_version();
    if (!v || std::strcmp(v, kImguiVersion) != 0) {
        turn_off(std::string("imgui ") + (v ? v : "(none)") + " != " + kImguiVersion);
        return false;
    }
    void* ctx = g_api->imgui_context();
    if (!ctx)
        return false; // no overlay frame yet; asked again at the next draw
    if (!bind(ctx)) {
        turn_off("imgui allocators missing");
        return false;
    }
    g_assert_hit = false;
    CheckCtx c = {false, false, "", nullptr};
    uint32_t code = 0;
    const bool ran = seh_call(check_layout, &c, &code);
    unbind();
    if (!ran) {
        char why[192];
        std::snprintf(why, sizeof why, "imgui layout mismatch: %s (fault 0x%08X)", c.at, code);
        turn_off(why);
        return false;
    }
    if (!c.ok || c.threw || g_assert_hit) {
        std::string why = "imgui layout mismatch: ";
        why += c.failed ? c.failed : c.threw ? "exception" : "imgui assert";
        if (g_assert_hit)
            why += std::string(" (") + g_assert_expr + ")";
        turn_off(why);
        return false;
    }
    g_state = State::On;
    logf("panel on (imgui %s)", v);
    return true;
}

} // namespace

// IM_ASSERT (imconfig.h): records the first failure, logs a few; never aborts.
void perf_imgui_assert(const char* expr, const char* file, int line)
{
    const char* base = file ? std::strrchr(file, '\\') : nullptr;
    char text[160];
    std::snprintf(text, sizeof text, "%s (%s:%d)", expr ? expr : "?", base ? base + 1 : file ? file : "?", line);
    if (g_assert_logged < kAssertLogMax) {
        ++g_assert_logged;
        logf("imgui assert: %s", text);
    }
    if (g_assert_hit)
        return;
    g_assert_hit = true;
    std::memcpy(g_assert_expr, text, sizeof g_assert_expr);
}

void host_draw()
{
    try {
        if (g_state == State::Off || !g_perf_open.load(std::memory_order_acquire))
            return;
        void* ctx = g_api->imgui_context();
        if (!ctx)
            return;
        if (g_state == State::Pending && !host_init())
            return;
        if (!bind(ctx)) {
            turn_off("imgui allocators missing");
            return;
        }
        Frame f = {};
        g_assert_hit = false;
        uint32_t code = 0;
        if (!seh_call(draw_window, &f, &code) && !f.faulted) {
            f.faulted = true;
            f.code = code;
        }
        unbind();
        if (f.faulted) {
            char why[64];
            std::snprintf(why, sizeof why, "fault 0x%08X", f.code);
            turn_off(why);
        } else if (f.threw) {
            turn_off(std::string("exception: ") + f.what);
        } else if (g_assert_hit) {
            turn_off(std::string("imgui assert: ") + g_assert_expr);
        }
    } catch (...) {
        try {
            unbind();
            turn_off("exception");
        } catch (...) {
        }
    }
}

void host_shutdown()
{
    g_perf_open.store(false, std::memory_order_release);
}

bool host_menu_open()
{
    return g_state != State::Off && g_perf_open.load(std::memory_order_acquire);
}
