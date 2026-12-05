// The ProcessEvent inline detour, the standalone host's only game-thread driver
// (the Tempest runtime drives itself the same way): at the outermost event on
// the game thread it runs the pump (mod init, queued jobs) and, when Present took
// the previous frame, builds the next overlay frame. Every other call, and every
// call on another thread, goes straight to the original.
//
// The patch is a 5-byte jmp to a relay next to the image; the trampoline holds
// the relocated prologue. A small x64 length decoder covers the instructions a
// prologue (or another hooker's jmp) starts with and refuses anything else.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include "sa.h"

#include "../api.h"

#include <windows.h>
#include <tlhelp32.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace sa {
namespace {

ProcessEventFn g_orig = nullptr;
uint32_t g_tid = 0;
int g_depth = 0;     // game thread only
bool g_in_work = false;
std::atomic<bool> g_work_dead{false};

// ---- length decoder ---------------------------------------------------------
struct Insn {
    size_t len = 0;
    size_t disp_at = 0; // offset of a rip-relative disp32 (0 = none)
    bool jmp_rel32 = false;
};

bool modrm(const uint8_t* p, size_t at, Insn& in, size_t imm_after)
{
    const uint8_t m = p[at];
    const uint8_t mod = m >> 6;
    const uint8_t rm = m & 7;
    size_t len = at + 1;
    if (mod != 3 && rm == 4) {
        const uint8_t base = p[len] & 7;
        ++len;
        if (mod == 0 && base == 5)
            len += 4;
    }
    if (mod == 0 && rm == 5) {
        in.disp_at = len;
        len += 4;
    } else if (mod == 1) {
        len += 1;
    } else if (mod == 2) {
        len += 4;
    }
    in.len = len + imm_after;
    return true;
}

bool decode(const uint8_t* p, Insn& in)
{
    size_t i = 0;
    bool opsize = false;
    while (p[i] == 0x66 || p[i] == 0xF2 || p[i] == 0xF3) {
        opsize |= p[i] == 0x66;
        ++i;
    }
    bool rex_w = false;
    if ((p[i] & 0xF0) == 0x40) {
        rex_w = (p[i] & 0x08) != 0;
        ++i;
    }
    const uint8_t op = p[i];
    const size_t imm32 = opsize ? 2 : 4;
    if (op >= 0x50 && op <= 0x5F) {
        in.len = i + 1;
        return true;
    }
    if (op == 0x90) {
        in.len = i + 1;
        return true;
    }
    if (op >= 0xB8 && op <= 0xBF) {
        in.len = i + 1 + (rex_w ? 8 : imm32);
        return true;
    }
    if (op == 0xE9 && i == 0) {
        in.len = 5;
        in.jmp_rel32 = true;
        return true;
    }
    switch (op) {
    case 0x01: case 0x03: case 0x09: case 0x0B: case 0x21: case 0x23: case 0x29: case 0x2B:
    case 0x31: case 0x33: case 0x39: case 0x3B: case 0x84: case 0x85: case 0x87: case 0x88:
    case 0x89: case 0x8A: case 0x8B: case 0x8D: case 0xFF:
        return modrm(p, i + 1, in, 0);
    case 0x80: case 0x83: case 0xC0: case 0xC1: case 0xC6: case 0x6B:
        return modrm(p, i + 1, in, 1);
    case 0x81: case 0xC7: case 0x69:
        return modrm(p, i + 1, in, imm32);
    case 0x0F: {
        const uint8_t op2 = p[i + 1];
        switch (op2) {
        case 0x1F: case 0x10: case 0x11: case 0x28: case 0x29: case 0xB6: case 0xB7: case 0xBE: case 0xBF:
            return modrm(p, i + 2, in, 0);
        default:
            return false;
        }
    }
    default:
        return false;
    }
}

// ---- memory near the target ---------------------------------------------------
uint8_t* alloc_near(uintptr_t target, size_t size)
{
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    const uintptr_t gran = si.dwAllocationGranularity;
    const uintptr_t lo = target > 0x70000000 ? target - 0x70000000 : gran;
    const uintptr_t hi = target + 0x70000000;
    for (uintptr_t at = (lo + gran - 1) & ~(gran - 1); at < hi;) {
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery(reinterpret_cast<void*>(at), &mbi, sizeof mbi))
            break;
        if (mbi.State == MEM_FREE) {
            void* p = VirtualAlloc(reinterpret_cast<void*>(at), size, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
            if (p)
                return static_cast<uint8_t*>(p);
        }
        const uintptr_t next = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
        at = (next + gran - 1) & ~(gran - 1);
    }
    return nullptr;
}

bool fits32(intptr_t v)
{
    return v >= INT32_MIN && v <= INT32_MAX;
}

void emit_abs_jmp(uint8_t* at, uintptr_t to)
{
    at[0] = 0xFF;
    at[1] = 0x25;
    std::memset(at + 2, 0, 4);
    std::memcpy(at + 6, &to, 8);
}

// ---- thread freeze --------------------------------------------------------------
struct Frozen {
    std::vector<HANDLE> threads;
};

void freeze(Frozen& f)
{
    const DWORD pid = GetCurrentProcessId();
    const DWORD self = GetCurrentThreadId();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE)
        return;
    THREADENTRY32 te{};
    te.dwSize = sizeof te;
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != pid || te.th32ThreadID == self)
            continue;
        HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_SET_CONTEXT, FALSE, te.th32ThreadID);
        if (!h)
            continue;
        if (SuspendThread(h) == static_cast<DWORD>(-1)) {
            CloseHandle(h);
            continue;
        }
        f.threads.push_back(h);
    }
    CloseHandle(snap);
}

// Moves any thread parked inside the stolen bytes onto the trampoline copy.
void move_ips(Frozen& f, uintptr_t target, const std::vector<std::pair<size_t, size_t>>& map, size_t stolen,
              uintptr_t tramp)
{
    for (HANDLE h : f.threads) {
        CONTEXT c{};
        c.ContextFlags = CONTEXT_CONTROL;
        if (!GetThreadContext(h, &c))
            continue;
        if (c.Rip < target || c.Rip >= target + stolen)
            continue;
        const size_t off = static_cast<size_t>(c.Rip - target);
        for (const auto& m : map) {
            if (m.first == off) {
                c.Rip = tramp + m.second;
                SetThreadContext(h, &c);
                break;
            }
        }
    }
}

void thaw(Frozen& f)
{
    for (HANDLE h : f.threads) {
        ResumeThread(h);
        CloseHandle(h);
    }
    f.threads.clear();
}

// ---- the detour -----------------------------------------------------------------
void work_thunk(void*)
{
    try {
        pump();
        overlay_build();
    } catch (...) {
    }
}

void __fastcall pe_detour(void* self, void* fn, void* params, void* result)
{
    if (GetCurrentThreadId() != g_tid) {
        g_orig(self, fn, params, result);
        return;
    }
    if (g_depth == 0 && !g_in_work && !g_work_dead.load(std::memory_order_relaxed)) {
        g_in_work = true;
        uint32_t code = 0;
        if (!seh_call(work_thunk, nullptr, &code)) {
            g_work_dead.store(true);
            log("standalone: fault 0x%08X in the game-thread pump; panel and jobs stopped", code);
        }
        g_in_work = false;
    }
    ++g_depth;
    g_orig(self, fn, params, result);
    --g_depth;
}

} // namespace

ProcessEventFn process_event_original()
{
    return g_orig ? g_orig : reinterpret_cast<ProcessEventFn>(refs().process_event);
}

bool detour_install(std::string* why)
{
    const uintptr_t target = refs().process_event;
    g_tid = main_thread_id();
    if (!target || !g_tid) {
        *why = "no ProcessEvent / game thread";
        return false;
    }
    const auto* code = reinterpret_cast<const uint8_t*>(target);

    // Decode whole instructions until at least 5 bytes are covered.
    std::vector<Insn> insns;
    size_t stolen = 0;
    while (stolen < 5) {
        Insn in;
        if (!decode(code + stolen, in) || in.len == 0 || in.len > 15) {
            char hex[64];
            std::snprintf(hex, sizeof hex, "%02X %02X %02X %02X", code[stolen], code[stolen + 1], code[stolen + 2],
                          code[stolen + 3]);
            *why = std::string("ProcessEvent prologue not decodable at +") + std::to_string(stolen) + ": " + hex;
            return false;
        }
        insns.push_back(in);
        stolen += in.len;
        if (in.jmp_rel32)
            break; // nothing after an unconditional jmp is reached through here
    }

    uint8_t* block = alloc_near(target, 0x100);
    if (!block) {
        *why = "no memory within 2 GB of ProcessEvent";
        return false;
    }
    uint8_t* relay = block;        // jmp [rip+0] -> pe_detour
    uint8_t* tramp = block + 0x20; // relocated prologue, then jmp back
    emit_abs_jmp(relay, reinterpret_cast<uintptr_t>(&pe_detour));

    std::vector<std::pair<size_t, size_t>> map; // (offset in target, offset in trampoline)
    size_t src = 0, dst = 0;
    for (const Insn& in : insns) {
        map.emplace_back(src, dst);
        if (in.jmp_rel32) {
            int32_t rel = 0;
            std::memcpy(&rel, code + src + 1, 4);
            emit_abs_jmp(tramp + dst, target + src + 5 + static_cast<intptr_t>(rel));
            dst += 14;
        } else {
            std::memcpy(tramp + dst, code + src, in.len);
            if (in.disp_at) {
                int32_t disp = 0;
                std::memcpy(&disp, code + src + in.disp_at, 4);
                const uintptr_t abs = target + src + in.len + static_cast<intptr_t>(disp);
                const intptr_t nd = static_cast<intptr_t>(abs) -
                                    static_cast<intptr_t>(reinterpret_cast<uintptr_t>(tramp) + dst + in.len);
                if (!fits32(nd)) {
                    VirtualFree(block, 0, MEM_RELEASE);
                    *why = "rip-relative operand out of range after relocation";
                    return false;
                }
                const int32_t d32 = static_cast<int32_t>(nd);
                std::memcpy(tramp + dst + in.disp_at, &d32, 4);
            }
            dst += in.len;
        }
        src += in.len;
    }
    if (!insns.back().jmp_rel32)
        emit_abs_jmp(tramp + dst, target + stolen);
    FlushInstructionCache(GetCurrentProcess(), block, 0x100);

    const intptr_t rel = static_cast<intptr_t>(reinterpret_cast<uintptr_t>(relay)) - static_cast<intptr_t>(target + 5);
    if (!fits32(rel)) {
        VirtualFree(block, 0, MEM_RELEASE);
        *why = "relay out of rel32 range";
        return false;
    }
    uint8_t patch[16];
    std::memcpy(patch, code, sizeof patch);
    patch[0] = 0xE9;
    const int32_t r32 = static_cast<int32_t>(rel);
    std::memcpy(patch + 1, &r32, 4);
    for (size_t k = 5; k < stolen; ++k)
        patch[k] = 0x90;

    g_orig = reinterpret_cast<ProcessEventFn>(tramp);
    DWORD old = 0;
    if (!VirtualProtect(reinterpret_cast<void*>(target), sizeof patch, PAGE_EXECUTE_READWRITE, &old)) {
        g_orig = nullptr;
        VirtualFree(block, 0, MEM_RELEASE);
        *why = "VirtualProtect failed";
        return false;
    }
    Frozen f;
    freeze(f);
    move_ips(f, target, map, stolen, reinterpret_cast<uintptr_t>(tramp));
    std::memcpy(reinterpret_cast<void*>(target), patch, stolen);
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(target), stolen);
    thaw(f);
    VirtualProtect(reinterpret_cast<void*>(target), sizeof patch, old, &old);
    log("standalone: ProcessEvent detour at %p (%zu bytes relocated), game thread %u", reinterpret_cast<void*>(target),
        stolen, g_tid);
    return true;
}

} // namespace sa
