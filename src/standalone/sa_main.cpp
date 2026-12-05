// The standalone host and the TempestApi shim.
//
// When perftweaks.dll is loaded without the Tempest runtime - injected, or listed
// in the d3d11 proxy's load list - DllMain starts a boot thread that hosts the mod
// itself: it resolves the UE3 object model (sa_engine), installs the ProcessEvent
// detour (sa_detour, the game-thread pump), creates its own ImGui overlay
// (sa_overlay) and hooks Present (sa_render). It then fills a TempestApi of its own
// from the sa_* functions and hands it to tempest_mod_init, so mod.cpp, host.cpp,
// scale.cpp and the perf_* code run unchanged in both modes.
//
// If the Tempest runtime is in the process it loads and initialises this mod the
// normal way (it calls tempest_mod_init, which sets g_api); the boot thread sees
// that and stands down, leaving the runtime in charge.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include "sa.h"

#include "../api.h"

#include <imgui.h>

#include <windows.h>

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

// The mod's real entry point (mod.cpp). We call it ourselves in standalone mode.
extern "C" __declspec(dllexport) int tempest_mod_init(const TempestApi* api, TempestMod* mod);

namespace sa {
namespace {

std::atomic<bool> g_active{false};       // boot decided to self-host
std::atomic<bool> g_inited{false};       // tempest_mod_init called (first pump)
HMODULE g_self = nullptr;
std::string g_dir;                       // directory of perftweaks.dll (for mod_dir)

TempestApi g_shim{};
// Opaque mod handle: the shim ignores it, it only has to be non-null and stable.
int g_mod_token = 0;
TempestMod* const g_shim_mod = reinterpret_cast<TempestMod*>(&g_mod_token);

// ---- logging ---------------------------------------------------------------
std::mutex g_log_mu;

// ---- registries the shim fills for the mod ---------------------------------
std::mutex g_reg_mu;
uint32_t g_next_id = 1;

struct DrawReg { uint32_t id; TempestDrawFn fn; void* user; };
struct KeyReg { uint32_t id; std::string combo; TempestKeyFn fn; void* user; uint32_t flags; };
struct CmdReg { uint32_t id; std::string name; TempestCommandFn fn; void* user; std::string help; };
struct LuaReg { uint32_t id; std::string name; TempestLuaFn fn; void* user; };

std::vector<DrawReg> g_draws;
std::vector<KeyReg> g_keys;
std::vector<CmdReg> g_cmds;
std::vector<LuaReg> g_luas;

struct Job { TempestJobFn fn; void* user; };
std::mutex g_job_mu;
std::vector<Job> g_jobs;

// SEH isolated into a helper with no C++ unwinding objects (avoids C2712).
void run_one_job(const Job& j, unsigned long* fault)
{
    *fault = 0;
    __try {
        j.fn(j.user);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *fault = GetExceptionCode();
    }
}

// ---- key combo parsing ------------------------------------------------------
int vk_of(const std::string& name)
{
    if (name.size() == 1) {
        char c = name[0];
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
        if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))
            return static_cast<unsigned char>(c);
    }
    std::string u;
    for (char c : name) u.push_back(static_cast<char>(c >= 'a' && c <= 'z' ? c - 'a' + 'A' : c));
    if (u.size() >= 2 && u[0] == 'F') {
        int n = std::atoi(u.c_str() + 1);
        if (n >= 1 && n <= 24) return VK_F1 + (n - 1);
    }
    if (u == "SPACE") return VK_SPACE;
    if (u == "ENTER" || u == "RETURN") return VK_RETURN;
    if (u == "ESC" || u == "ESCAPE") return VK_ESCAPE;
    if (u == "TAB") return VK_TAB;
    if (u == "INSERT" || u == "INS") return VK_INSERT;
    if (u == "DELETE" || u == "DEL") return VK_DELETE;
    if (u == "HOME") return VK_HOME;
    if (u == "END") return VK_END;
    if (u == "PAGEUP" || u == "PGUP") return VK_PRIOR;
    if (u == "PAGEDOWN" || u == "PGDN") return VK_NEXT;
    if (u == "UP") return VK_UP;
    if (u == "DOWN") return VK_DOWN;
    if (u == "LEFT") return VK_LEFT;
    if (u == "RIGHT") return VK_RIGHT;
    if (u == "BACKSPACE" || u == "BACK") return VK_BACK;
    return 0;
}

// Parses "Ctrl+Shift+F7" into a target vk and required modifier mask.
bool parse_combo(const std::string& combo, int& vk, bool& ctrl, bool& shift, bool& alt)
{
    vk = 0;
    ctrl = shift = alt = false;
    size_t start = 0;
    while (start <= combo.size()) {
        size_t plus = combo.find('+', start);
        std::string tok = combo.substr(start, plus == std::string::npos ? std::string::npos : plus - start);
        // trim
        while (!tok.empty() && (tok.front() == ' ' || tok.front() == '\t')) tok.erase(tok.begin());
        while (!tok.empty() && (tok.back() == ' ' || tok.back() == '\t')) tok.pop_back();
        std::string lo;
        for (char c : tok) lo.push_back(static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c));
        if (lo == "ctrl" || lo == "control") ctrl = true;
        else if (lo == "shift") shift = true;
        else if (lo == "alt") alt = true;
        else if (!tok.empty()) vk = vk_of(tok);
        if (plus == std::string::npos) break;
        start = plus + 1;
    }
    return vk != 0;
}

// ---- TempestApi shim implementations ---------------------------------------
void sh_log(TempestMod*, const char* text) { log("%s", text ? text : ""); }
const char* sh_mod_id(TempestMod*) { return "perftweaks"; }
const char* sh_mod_dir(TempestMod*) { return g_dir.c_str(); }

uint32_t sh_on(TempestMod*, const char*, TempestEventFn, void*) { return 0; }
uint32_t sh_before(TempestMod*, const char*, TempestBeforeFn, void*) { return 0; }

uint32_t sh_on_key(TempestMod*, const char* combo, TempestKeyFn fn, void* user, uint32_t flags)
{
    if (!combo || !fn) return 0;
    int vk; bool c, s, a;
    if (!parse_combo(combo, vk, c, s, a)) {
        log("on_key: unknown combo '%s'", combo);
        return 0;
    }
    std::lock_guard<std::mutex> lock(g_reg_mu);
    uint32_t id = g_next_id++;
    g_keys.push_back({id, combo, fn, user, flags});
    return id;
}

uint32_t sh_command(TempestMod*, const char* name, TempestCommandFn fn, void* user, const char* help)
{
    if (!name || !fn) return 0;
    std::lock_guard<std::mutex> lock(g_reg_mu);
    uint32_t id = g_next_id++;
    g_cmds.push_back({id, name, fn, user, help ? help : ""});
    return id;
}

uint32_t sh_queue(TempestMod*, TempestJobFn fn, void* user)
{
    if (!fn) return 0;
    std::lock_guard<std::mutex> lock(g_job_mu);
    g_jobs.push_back({fn, user});
    return 1;
}

uint32_t sh_on_draw(TempestMod*, TempestDrawFn fn, void* user)
{
    if (!fn) return 0;
    std::lock_guard<std::mutex> lock(g_reg_mu);
    uint32_t id = g_next_id++;
    g_draws.push_back({id, fn, user});
    return id;
}

uint32_t sh_lua_function(TempestMod*, const char* name, TempestLuaFn fn, void* user)
{
    if (!name || !fn) return 0;
    std::lock_guard<std::mutex> lock(g_reg_mu);
    uint32_t id = g_next_id++;
    g_luas.push_back({id, name, fn, user});
    return id;
}

int sh_off(TempestMod*, uint32_t id)
{
    if (!id) return 0;
    std::lock_guard<std::mutex> lock(g_reg_mu);
    auto drop = [id](auto& v) {
        for (size_t i = 0; i < v.size(); ++i)
            if (v[i].id == id) { v.erase(v.begin() + i); return true; }
        return false;
    };
    return (drop(g_draws) || drop(g_keys) || drop(g_cmds) || drop(g_luas)) ? 1 : 0;
}

const char* sh_imgui_version() { return IMGUI_VERSION; }

void sh_imgui_allocators(void** alloc_func, void** free_func, void** user_data)
{
    ImGuiMemAllocFunc a = nullptr;
    ImGuiMemFreeFunc f = nullptr;
    void* u = nullptr;
    ImGui::GetAllocatorFunctions(&a, &f, &u);
    if (alloc_func) *alloc_func = reinterpret_cast<void*>(a);
    if (free_func) *free_func = reinterpret_cast<void*>(f);
    if (user_data) *user_data = u;
}

void build_shim()
{
    TempestApi& a = g_shim;
    a.version = TEMPEST_API_VERSION;
    a.size = sizeof(TempestApi);

    a.log = sh_log;
    a.mod_id = sh_mod_id;
    a.mod_dir = sh_mod_dir;

    a.find_object = find_object;
    a.find_class = find_class;
    a.engine = engine;
    a.local_player = local_player;
    a.object_name = object_name;
    a.field = field;
    a.call = call;

    a.on = sh_on;
    a.before = sh_before;
    a.on_key = sh_on_key;
    a.command = sh_command;
    a.queue = sh_queue;
    a.on_draw = sh_on_draw;
    a.lua_function = sh_lua_function;
    a.off = sh_off;

    a.draw_line = draw_line;
    a.draw_rect = draw_rect;
    a.draw_rect_filled = draw_rect_filled;
    a.draw_circle = draw_circle;
    a.draw_text = draw_text;
    a.screen_size = screen_size;

    a.imgui_context = imgui_context;
    a.imgui_version = sh_imgui_version;
    a.imgui_allocators = sh_imgui_allocators;

    a.object_count = object_count;
    a.object_at = object_at;
    a.class_of = class_of;
    a.outer_of = outer_of;
    a.is_a = is_a;
    a.leaf_name = leaf_name;
    a.name_index = name_index;
    a.name_text = name_text;
    a.find_function = find_function;
    a.call_function = call_function;

    a.hook_vtable = nullptr; // the mod does not use these
    a.hook_native = nullptr;
}

// ---- main window discovery --------------------------------------------------
struct WinSearch { DWORD pid; HWND best; };

BOOL CALLBACK enum_win(HWND h, LPARAM lp)
{
    auto* s = reinterpret_cast<WinSearch*>(lp);
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (pid != s->pid) return TRUE;
    if (!IsWindowVisible(h) || GetWindow(h, GW_OWNER) != nullptr) return TRUE;
    RECT r;
    if (GetWindowRect(h, &r) && (r.right - r.left) > 200 && (r.bottom - r.top) > 200) {
        s->best = h;
        return FALSE;
    }
    return TRUE;
}

HWND find_main_window()
{
    WinSearch s{GetCurrentProcessId(), nullptr};
    EnumWindows(enum_win, reinterpret_cast<LPARAM>(&s));
    return s.best;
}

// A module whose base name contains "tempest" (other than ourselves): the fork
// runtime. If it is present it hosts this mod the normal way, so we stand down.
bool fork_runtime_present()
{
    HMODULE mods[1024];
    DWORD need = 0;
    // psapi via kernel32's K32* forwarders, so there is no hard psapi.dll import.
    HMODULE ps = GetModuleHandleW(L"kernel32.dll");
    if (!ps) return false;
    auto enum_mods = reinterpret_cast<BOOL(WINAPI*)(HANDLE, HMODULE*, DWORD, LPDWORD)>(
        reinterpret_cast<void*>(GetProcAddress(ps, "K32EnumProcessModules")));
    if (!enum_mods) return false;
    if (!enum_mods(GetCurrentProcess(), mods, sizeof mods, &need)) return false;
    size_t count = need / sizeof(HMODULE);
    if (count > 1024) count = 1024;
    auto base_name = reinterpret_cast<DWORD(WINAPI*)(HANDLE, HMODULE, LPWSTR, DWORD)>(
        reinterpret_cast<void*>(GetProcAddress(ps, "K32GetModuleBaseNameW")));
    for (size_t i = 0; i < count; ++i) {
        if (mods[i] == g_self) continue;
        wchar_t name[MAX_PATH] = {};
        if (base_name) base_name(GetCurrentProcess(), mods[i], name, MAX_PATH);
        else GetModuleFileNameW(mods[i], name, MAX_PATH);
        std::wstring w(name);
        for (auto& ch : w) ch = static_cast<wchar_t>(towlower(ch));
        // The runtime ships as paladins_scripting.dll (and loads mods such as
        // skinchanger.dll from a tempest-native path); match the runtime module
        // itself, not just the "tempest" brand, so we stand down when it is live.
        if (w.find(L"tempest") != std::wstring::npos ||
            w.find(L"paladins_scripting") != std::wstring::npos) return true;
    }
    return false;
}

DWORD WINAPI boot(void*)
{
    // Grace window: if the Tempest runtime loads us the normal way it calls
    // tempest_mod_init (which sets g_api) within a few hundred ms. Stand down then.
    for (int i = 0; i < 40; ++i) {
        if (g_api != nullptr) {
            log("tempest runtime initialised this mod; standalone host stands down");
            return 0;
        }
        if (fork_runtime_present()) {
            log("tempest runtime present; standalone host stands down");
            return 0;
        }
        Sleep(50);
    }

    log("standalone host starting (no tempest runtime in process)");

    std::string why;
    bool resolved = false;
    for (int i = 0; i < 100 && !resolved; ++i) { // up to ~10s for the engine
        why.clear();
        if (engine_resolve(&why)) { resolved = true; break; }
        Sleep(100);
    }
    if (!resolved) {
        log("engine resolve failed: %s", why.empty() ? "unknown" : why.c_str());
        return 0;
    }
    log("engine resolved (ProcessEvent %p)", reinterpret_cast<void*>(refs().process_event));

    // Load the XOR key table and confirm GNames/GObjects decode. Without this
    // g_keys stays empty and every reflection call (engine, local_player, ...)
    // early-outs to null. The keys and name pool can lag the engine pointer, so
    // retry for a few seconds.
    bool validated = false;
    for (int i = 0; i < 100 && !validated; ++i) {
        why.clear();
        if (engine_validate(&why)) { validated = true; break; }
        Sleep(100);
    }
    if (!validated) {
        log("engine validate failed: %s", why.empty() ? "unknown" : why.c_str());
        return 0;
    }
    log("engine validated; reflection live");

    if (!overlay_init(&why)) {
        log("overlay init failed: %s", why.c_str());
        return 0;
    }

    HWND hwnd = find_main_window();
    if (!hwnd) {
        log("game window not found; retrying");
        for (int i = 0; i < 50 && !hwnd; ++i) { Sleep(100); hwnd = find_main_window(); }
    }
    if (!hwnd) {
        log("game window not found; overlay off");
        return 0;
    }

    if (!present_hook_install(hwnd, &why)) {
        log("present hook failed: %s", why.c_str());
        return 0;
    }

    build_shim();

    if (!detour_install(&why)) {
        log("ProcessEvent detour failed: %s", why.c_str());
        return 0;
    }

    g_active.store(true, std::memory_order_release);
    log("standalone host active; pump driving on the game thread");
    return 0;
}

} // namespace

// ---- sa.h surface used by the other standalone modules ----------------------
void log(const char* fmt, ...)
{
    char line[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = std::vsnprintf(line, sizeof line - 2, fmt, ap);
    va_end(ap);
    if (n < 0) return;

    std::lock_guard<std::mutex> lock(g_log_mu);
    char out[1100];
    std::snprintf(out, sizeof out, "[perftweaks] %s\n", line);
    OutputDebugStringA(out);
    if (!g_dir.empty()) {
        std::string path = g_dir + "\\perftweaks-standalone.log";
        if (FILE* f = std::fopen(path.c_str(), "ab")) {
            std::fputs(out, f);
            std::fclose(f);
        }
    }
}

bool active() { return g_active.load(std::memory_order_acquire); }

void pump()
{
    if (!g_active.load(std::memory_order_acquire)) return;

    if (!g_inited.load(std::memory_order_acquire)) {
        g_inited.store(true, std::memory_order_release);
        if (g_api != nullptr) {
            // The runtime beat us to it after all; leave it in charge.
            g_active.store(false, std::memory_order_release);
            return;
        }
        int rc = tempest_mod_init(&g_shim, g_shim_mod);
        if (rc != 0) {
            log("tempest_mod_init returned %d; standalone host disabled", rc);
            g_active.store(false, std::memory_order_release);
            return;
        }
        log("mod initialised in standalone mode");
    }

    std::vector<Job> jobs;
    {
        std::lock_guard<std::mutex> lock(g_job_mu);
        jobs.swap(g_jobs);
    }
    for (const Job& j : jobs) {
        unsigned long fault = 0;
        run_one_job(j, &fault);
        if (fault)
            log("queued job faulted (0x%08lX)", fault);
    }
}

void run_draw_callbacks()
{
    std::vector<DrawReg> draws;
    {
        std::lock_guard<std::mutex> lock(g_reg_mu);
        draws = g_draws;
    }
    auto* ctx = static_cast<ImGuiContext*>(imgui_context());
    for (const DrawReg& d : draws) {
        ImGui::SetCurrentContext(ctx);
        try {
            d.fn(d.user);
        } catch (...) {
            log("on_draw callback threw");
        }
        ImGui::SetCurrentContext(ctx); // host_draw unbinds; restore for the next one
    }
}

bool menu_open()
{
    TempestLuaFn fn = nullptr;
    void* user = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_reg_mu);
        for (const LuaReg& l : g_luas)
            if (l.name == "menu_open") { fn = l.fn; user = l.user; break; }
    }
    if (!fn) return false;
    TempestValue rets[1] = {};
    int n = 0;
    try {
        n = fn(user, nullptr, 0, rets, 1);
    } catch (...) {
        return false;
    }
    return n >= 1 && rets[0].type == TEMPEST_BOOL && rets[0].b != 0;
}

bool run_key_bindings(uint32_t vk, bool down, bool repeat)
{
    std::vector<KeyReg> keys;
    {
        std::lock_guard<std::mutex> lock(g_reg_mu);
        keys = g_keys;
    }
    bool swallow = false;
    for (const KeyReg& kb : keys) {
        int tvk; bool c, s, a;
        if (!parse_combo(kb.combo, tvk, c, s, a)) continue;
        if (static_cast<uint32_t>(tvk) != vk) continue;
        const bool want_up = (kb.flags & TEMPEST_KEY_UP) != 0;
        if (down == want_up) continue; // fire on press, or on release when KEY_UP
        if (repeat && (kb.flags & TEMPEST_KEY_REPEAT) == 0) continue;
        if (c && !(GetAsyncKeyState(VK_CONTROL) & 0x8000)) continue;
        if (s && !(GetAsyncKeyState(VK_SHIFT) & 0x8000)) continue;
        if (a && !(GetAsyncKeyState(VK_MENU) & 0x8000)) continue;
        int r = 0;
        try {
            r = kb.fn(kb.user);
        } catch (...) {
            r = 0;
        }
        if (r == 1) swallow = true;
    }
    return swallow;
}

} // namespace sa

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH) {
        sa::g_self = reinterpret_cast<HMODULE>(inst);
        DisableThreadLibraryCalls(inst);
        wchar_t path[MAX_PATH] = {};
        if (GetModuleFileNameW(inst, path, MAX_PATH)) {
            if (wchar_t* slash = wcsrchr(path, L'\\')) *slash = 0;
            char utf8[MAX_PATH * 3] = {};
            WideCharToMultiByte(CP_UTF8, 0, path, -1, utf8, sizeof utf8, nullptr, nullptr);
            sa::g_dir = utf8;
        }
        if (HANDLE t = CreateThread(nullptr, 0, sa::boot, nullptr, 0, nullptr))
            CloseHandle(t);
    }
    return TRUE;
}
