// The UE3 (Paladins 8.1, Win64) object model for the standalone host: the same
// signatures, XOR-encrypted GNames/GObjects decoding and reflection walks as the
// Tempest runtime (crates/paladins-scripting/src/unreal, data/signatures.toml).
// Every read is fault-guarded. Game thread only once booted; boot itself runs
// before the ProcessEvent detour exists, so nothing here is locked.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include "sa.h"

#include <windows.h>
#include <tlhelp32.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace sa {
namespace {

// ---- UE3 8.1 Win64 layout (unreal/layout.rs) ----------------------------------
constexpr uintptr_t kCheatArrayCount = 0x0C;
constexpr uintptr_t kTArrayCount = 0x08;
constexpr uintptr_t kFNameEntryIndex = 0x08;
constexpr uintptr_t kFNameEntryName = 0x14;
constexpr uintptr_t kObjIndex = 0x38;
constexpr uintptr_t kObjOuter = 0x40;
constexpr uintptr_t kObjName = 0x48;
constexpr uintptr_t kObjClass = 0x50;
constexpr uintptr_t kFieldNext = 0x60;
constexpr uintptr_t kStructSuper = 0x78;
constexpr uintptr_t kStructChildren = 0x80;
constexpr uintptr_t kPropArrayDim = 0x68;
constexpr uintptr_t kPropElementSize = 0x6C;
constexpr uintptr_t kPropFlags = 0x70;
constexpr uintptr_t kPropOffset = 0x7C;
constexpr uintptr_t kPropExt = 0x98;

constexpr int kMaxChain = 64;
constexpr int kMaxChildren = 4096;
constexpr size_t kMaxText = 1024;

// ---- guarded reads --------------------------------------------------------------
bool rd_raw(uintptr_t a, void* out, size_t n)
{
    if (a < 0x10000 || a + n < a)
        return false;
    __try {
        std::memcpy(out, reinterpret_cast<const void*>(a), n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

template <class T> bool rd(uintptr_t a, T& v)
{
    return rd_raw(a, &v, sizeof v);
}

uintptr_t rp(uintptr_t a)
{
    uintptr_t v = 0;
    return rd(a, v) ? v : 0;
}

// A NUL-terminated string of 1- or 2-byte units, read a chunk at a time (one
// unit at a time where a chunk crosses into an unreadable page).
template <class Unit> bool rd_text(uintptr_t a, std::basic_string<Unit>& out)
{
    out.clear();
    Unit chunk[64];
    while (out.size() < kMaxText) {
        if (rd_raw(a, chunk, sizeof chunk)) {
            for (Unit u : chunk) {
                if (u == 0)
                    return true;
                out.push_back(u);
            }
            a += sizeof chunk;
            continue;
        }
        Unit u = 0;
        if (!rd(a, u))
            return false;
        if (u == 0)
            return true;
        out.push_back(u);
        a += sizeof u;
    }
    return true;
}

std::string narrow(const std::wstring& w)
{
    if (w.empty())
        return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(n > 0 ? n : 0), '\0');
    if (n > 0)
        WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

std::string lower(std::string s)
{
    for (char& c : s)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

size_t copy_out(const std::string& s, char* buf, size_t cap)
{
    if (buf && cap) {
        const size_t n = std::min(s.size(), cap - 1);
        std::memcpy(buf, s.data(), n);
        buf[n] = '\0';
    }
    return s.size();
}

// ---- state ----------------------------------------------------------------------
Refs g_refs;
bool g_resolved = false;
uint32_t g_main_tid = 0;
std::vector<uintptr_t> g_keys;

std::vector<std::string> g_names;
std::vector<uint8_t> g_name_have;
std::unordered_map<std::string, int32_t> g_name_lookup;
bool g_name_lookup_built = false;

std::unordered_map<std::string, uintptr_t> g_classes;
std::unordered_set<std::string> g_missing_classes;

struct Prop {
    uintptr_t ptr = 0;
    std::string name;
    std::string class_name;
    uint32_t offset = 0;
    uint32_t elem = 0;
    uint32_t dim = 0;
    uint64_t flags = 0;
    uintptr_t ext = 0;
};

// (struct, lower-cased name) -> result, valid while the struct's own class pointer
// and FName index are unchanged (an address the GC reused is walked again).
struct CacheKey {
    uintptr_t strct;
    std::string name;
    bool operator==(const CacheKey& o) const { return strct == o.strct && name == o.name; }
};
struct CacheKeyHash {
    size_t operator()(const CacheKey& k) const { return std::hash<uintptr_t>()(k.strct) * 31 + std::hash<std::string>()(k.name); }
};
struct Fingerprint {
    uintptr_t cls;
    uint32_t name;
    bool operator==(const Fingerprint& o) const { return cls == o.cls && name == o.name; }
};
struct CachedProp {
    Fingerprint at;
    bool found;
    Prop prop;
    uintptr_t prop_cls; // the property object's own class when cached
};
struct CachedFunc {
    Fingerprint at;
    uintptr_t fn;
};
std::unordered_map<CacheKey, CachedProp, CacheKeyHash> g_prop_cache;
std::unordered_map<CacheKey, CachedFunc, CacheKeyHash> g_func_cache;
constexpr size_t kCacheCap = 16384;

// ---- signatures (data/signatures.toml, Win64) -----------------------------------
struct Pattern {
    std::vector<int> bytes; // -1 = wildcard
};

Pattern parse(const char* text)
{
    Pattern p;
    const char* s = text;
    while (*s) {
        while (*s == ' ')
            ++s;
        if (!*s)
            break;
        if (*s == '?') {
            p.bytes.push_back(-1);
            while (*s == '?')
                ++s;
        } else {
            p.bytes.push_back(static_cast<int>(std::strtoul(s, nullptr, 16)));
            s += 2;
        }
    }
    return p;
}

struct Section {
    uintptr_t base;
    size_t size;
};

std::vector<Section> code_sections(uintptr_t image)
{
    std::vector<Section> out;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(image);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(image + dos->e_lfanew);
    const IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
        if (sec[i].Characteristics & IMAGE_SCN_MEM_EXECUTE)
            out.push_back({image + sec[i].VirtualAddress, sec[i].Misc.VirtualSize});
    }
    return out;
}

bool scan_section(const Section& s, const Pattern& p, std::vector<uintptr_t>& hits)
{
    const size_t n = p.bytes.size();
    if (s.size < n)
        return true;
    const auto* base = reinterpret_cast<const uint8_t*>(s.base);
    const int first = p.bytes[0];
    __try {
        for (size_t i = 0; i + n <= s.size; ++i) {
            if (first >= 0 && base[i] != first)
                continue;
            size_t j = 1;
            for (; j < n; ++j) {
                const int b = p.bytes[j];
                if (b >= 0 && base[i + j] != b)
                    break;
            }
            if (j == n) {
                if (hits.size() > 8)
                    return true;
                hits.push_back(s.base + i);
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    return true;
}

// One unique match of `pattern`, then a rip-relative (disp, next) or call target.
enum class Kind { Rip, Call };
uintptr_t resolve_sig(const std::vector<Section>& secs, const char* name, const char* pattern, Kind kind, uintptr_t disp,
                      uintptr_t next, std::string* why)
{
    const Pattern p = parse(pattern);
    std::vector<uintptr_t> hits;
    for (const Section& s : secs)
        scan_section(s, p, hits);
    if (hits.size() != 1) {
        *why = std::string(name) + (hits.empty() ? ": no match" : ": ambiguous (" + std::to_string(hits.size()) + " matches)");
        return 0;
    }
    int32_t rel = 0;
    if (!rd(hits[0] + disp, rel)) {
        *why = std::string(name) + ": unreadable operand";
        return 0;
    }
    if (kind == Kind::Call)
        return hits[0] + disp + 4 + static_cast<intptr_t>(rel);
    return hits[0] + next + static_cast<intptr_t>(rel);
}

// The earliest-created thread of the process and its TEB.
uint32_t earliest_thread()
{
    const DWORD pid = GetCurrentProcessId();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE)
        return 0;
    THREADENTRY32 te{};
    te.dwSize = sizeof te;
    uint32_t best = 0;
    ULONGLONG best_time = ~0ull;
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != pid)
            continue;
        HANDLE h = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, te.th32ThreadID);
        if (!h)
            continue;
        FILETIME c{}, e{}, k{}, u{};
        if (GetThreadTimes(h, &c, &e, &k, &u)) {
            const ULONGLONG t = (static_cast<ULONGLONG>(c.dwHighDateTime) << 32) | c.dwLowDateTime;
            if (t < best_time) {
                best_time = t;
                best = te.th32ThreadID;
            }
        }
        CloseHandle(h);
    }
    CloseHandle(snap);
    return best;
}

uintptr_t teb_of(uint32_t tid)
{
    struct Tbi {
        LONG exit_status;
        PVOID teb;
        PVOID client_id[2];
        ULONG_PTR affinity;
        LONG priority;
        LONG base_priority;
    };
    using QueryFn = LONG(NTAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);
    auto query = reinterpret_cast<QueryFn>(
        reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationThread")));
    if (!query)
        return 0;
    HANDLE h = OpenThread(THREAD_QUERY_INFORMATION, FALSE, tid);
    if (!h)
        return 0;
    Tbi info{};
    const LONG st = query(h, 0, &info, sizeof info, nullptr);
    CloseHandle(h);
    return st < 0 ? 0 : reinterpret_cast<uintptr_t>(info.teb);
}

// ---- tables ---------------------------------------------------------------------
int32_t cheat_count(uintptr_t array)
{
    int32_t n = 0;
    return rd(array + kCheatArrayCount, n) ? n : 0;
}

uintptr_t cheat_entry(uintptr_t array, int32_t index)
{
    if (index < 0 || g_keys.empty())
        return 0;
    const uintptr_t data = rp(array);
    if (!data)
        return 0;
    const uintptr_t raw = rp(data + static_cast<uintptr_t>(index) * sizeof(uintptr_t));
    if (!raw)
        return 0;
    return raw ^ g_keys[static_cast<uint32_t>(index) & g_refs.mask];
}

int32_t name_count()
{
    return cheat_count(g_refs.gnames);
}

const std::string* name_at(int32_t index)
{
    if (index < 0)
        return nullptr;
    const size_t i = static_cast<size_t>(index);
    if (i < g_name_have.size() && g_name_have[i])
        return &g_names[i];
    const uintptr_t entry = cheat_entry(g_refs.gnames, index);
    if (!entry)
        return nullptr;
    int32_t packed = 0;
    if (!rd(entry + kFNameEntryIndex, packed))
        return nullptr;
    std::string text;
    if (packed & 1) {
        std::wstring w;
        if (!rd_text<wchar_t>(entry + kFNameEntryName, w))
            return nullptr;
        text = narrow(w);
    } else if (!rd_text<char>(entry + kFNameEntryName, text)) {
        return nullptr;
    }
    if (i >= g_names.size()) {
        const size_t n = std::max(i + 1, static_cast<size_t>(std::max(name_count(), 0)));
        g_names.resize(n);
        g_name_have.resize(n, 0);
    }
    g_names[i] = std::move(text);
    g_name_have[i] = 1;
    return &g_names[i];
}

bool fname(uintptr_t at, std::string& out)
{
    int32_t index = 0;
    uint32_t number = 0;
    if (!rd(at, index) || !rd(at + 4, number))
        return false;
    const std::string* base = name_at(index);
    if (!base)
        return false;
    out = *base;
    if (number > 0)
        out += "_" + std::to_string(number - 1);
    return true;
}

int32_t obj_count()
{
    return cheat_count(g_refs.gobjects);
}

uintptr_t obj_at(int32_t index)
{
    if (index < 0 || index >= obj_count())
        return 0;
    return cheat_entry(g_refs.gobjects, index);
}

bool readable_header(uintptr_t obj)
{
    uint8_t buf[kObjClass + sizeof(uintptr_t)];
    return rd_raw(obj, buf, sizeof buf);
}

uintptr_t cls_of(uintptr_t obj)
{
    return rp(obj + kObjClass);
}

bool obj_name(uintptr_t obj, std::string& out)
{
    return fname(obj + kObjName, out);
}

bool cls_name(uintptr_t obj, std::string& out)
{
    const uintptr_t c = cls_of(obj);
    return c && obj_name(c, out);
}

bool obj_path(uintptr_t obj, std::string& out)
{
    std::vector<std::string> parts;
    uintptr_t at = obj;
    for (int i = 0; i < kMaxChain && at; ++i) {
        std::string n;
        if (!obj_name(at, n))
            return false;
        parts.push_back(std::move(n));
        at = rp(at + kObjOuter);
    }
    out.clear();
    for (auto it = parts.rbegin(); it != parts.rend(); ++it) {
        if (!out.empty())
            out += '.';
        out += *it;
    }
    return true;
}

bool full_name(uintptr_t obj, std::string& out)
{
    std::string c, p;
    if (!cls_name(obj, c) || !obj_path(obj, p))
        return false;
    out = c + " " + p;
    return true;
}

bool looks_like_object(uintptr_t obj)
{
    if (!readable_header(obj))
        return false;
    const uintptr_t c = cls_of(obj);
    if (!c || !readable_header(c))
        return false;
    std::string a, b;
    return obj_name(obj, a) && obj_name(c, b);
}

bool is_live(uintptr_t ptr)
{
    if (!ptr || g_keys.empty())
        return false;
    int32_t idx = -1;
    return rd(ptr + kObjIndex, idx) && idx >= 0 && obj_at(idx) == ptr;
}

bool inherits(uintptr_t obj, uintptr_t cls)
{
    uintptr_t at = cls_of(obj);
    for (int i = 0; i < kMaxChain && at; ++i) {
        if (at == cls)
            return true;
        at = rp(at + kStructSuper);
    }
    return false;
}

Fingerprint fingerprint(uintptr_t strct)
{
    uint32_t n = ~0u;
    rd(strct + kObjName, n);
    return {cls_of(strct), n};
}

bool prop_of(uintptr_t ptr, Prop& p)
{
    if (!readable_header(ptr))
        return false;
    std::string cn;
    if (!cls_name(ptr, cn) || cn.size() < 8 || cn.compare(cn.size() - 8, 8, "Property") != 0)
        return false;
    p.ptr = ptr;
    p.class_name = cn;
    p.ext = rp(ptr + kPropExt);
    return obj_name(ptr, p.name) && rd(ptr + kPropOffset, p.offset) && rd(ptr + kPropElementSize, p.elem) &&
           rd(ptr + kPropArrayDim, p.dim) && rd(ptr + kPropFlags, p.flags);
}

// Calls visit(child) for strct's children, then its supers', nearest first;
// stops when visit returns true.
template <class F> bool walk_children(uintptr_t strct, F visit)
{
    uintptr_t level = strct;
    for (int d = 0; d < kMaxChain && level && readable_header(level); ++d) {
        uintptr_t child = rp(level + kStructChildren);
        for (int n = 0; n < kMaxChildren && child && readable_header(child); ++n) {
            if (visit(child))
                return true;
            child = rp(child + kFieldNext);
        }
        level = rp(level + kStructSuper);
    }
    return false;
}

bool find_prop(uintptr_t strct, const std::string& lname, Prop& out)
{
    CacheKey key{strct, lname};
    const Fingerprint print = fingerprint(strct);
    auto it = g_prop_cache.find(key);
    if (it != g_prop_cache.end() && it->second.at == print &&
        (!it->second.found || cls_of(it->second.prop.ptr) == it->second.prop_cls)) {
        if (it->second.found)
            out = it->second.prop;
        return it->second.found;
    }
    Prop found;
    const bool hit = walk_children(strct, [&](uintptr_t child) {
        Prop p;
        if (prop_of(child, p) && lower(p.name) == lname) {
            found = std::move(p);
            return true;
        }
        return false;
    });
    if (g_prop_cache.size() >= kCacheCap)
        g_prop_cache.clear();
    g_prop_cache[key] = {print, hit, found, hit ? cls_of(found.ptr) : 0};
    if (hit)
        out = found;
    return hit;
}

uintptr_t find_func(uintptr_t strct, const std::string& lname)
{
    CacheKey key{strct, lname};
    const Fingerprint print = fingerprint(strct);
    auto it = g_func_cache.find(key);
    if (it != g_func_cache.end() && it->second.at == print)
        return it->second.fn;
    uintptr_t found = 0;
    walk_children(strct, [&](uintptr_t child) {
        std::string cn, n;
        if (cls_name(child, cn) && cn == "Function" && obj_name(child, n) && lower(n) == lname) {
            found = child;
            return true;
        }
        return false;
    });
    if (g_func_cache.size() >= kCacheCap)
        g_func_cache.clear();
    g_func_cache[key] = {print, found};
    return found;
}

const char* kind_label(const std::string& class_name)
{
    static const struct {
        const char* cls;
        const char* label;
    } kinds[] = {{"IntProperty", "int"},       {"FloatProperty", "float"},   {"ByteProperty", "byte"},
                 {"BoolProperty", "bool"},     {"NameProperty", "name"},     {"StrProperty", "str"},
                 {"ObjectProperty", "object"}, {"ClassProperty", "class"},   {"StructProperty", "struct"},
                 {"ArrayProperty", "array"},   {"MapProperty", "map"}};
    for (const auto& k : kinds)
        if (class_name == k.cls)
            return k.label;
    return nullptr;
}

} // namespace

const Refs& refs()
{
    return g_refs;
}

uint32_t main_thread_id()
{
    if (!g_main_tid)
        g_main_tid = earliest_thread();
    return g_main_tid;
}

bool engine_resolve(std::string* why)
{
    if (g_resolved)
        return true;
    const uintptr_t image = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    const std::vector<Section> secs = code_sections(image);
    Refs r;
    r.gobjects = resolve_sig(secs, "gobjects", "48 8B 05 ? ? ? ? 4C 8B 04 0A 4C 33 04 F0 44", Kind::Rip, 3, 7, why);
    if (!r.gobjects)
        return false;
    r.gnames = resolve_sig(secs, "gnames", "48 8B 05 ? ? ? ? B9 ? ? ? ? 48 8B 0C 0A 48 BA", Kind::Rip, 3, 7, why);
    if (!r.gnames)
        return false;
    r.gengine = resolve_sig(secs, "gengine", "48 8B 0D ? ? ? ? 48 85 C9 0F 84 ? ? ? ? 48 39 B9 E8 06 00 00", Kind::Rip, 3,
                            7, why);
    if (!r.gengine)
        return false;
    r.process_event = resolve_sig(secs, "process_event", "E8 ? ? ? ? 8D 4E ? 41 3B CD", Kind::Call, 1, 0, why);
    if (!r.process_event)
        return false;
    // A call to the XOR helper; the key mask is its `and reg, imm32` at +0x65.
    const uintptr_t helper = resolve_sig(secs, "mask", "E8 ? ? ? ? 85 C0 75 0F 48 8B 03", Kind::Call, 1, 0, why);
    if (!helper || !rd(helper + 0x65, r.mask)) {
        if (helper)
            *why = "mask: unreadable";
        return false;
    }
    if (r.mask == 0 || (r.mask & (r.mask + 1)) != 0 || r.mask >= (1u << 20)) {
        *why = "mask " + std::to_string(r.mask) + " is not (2^n)-1";
        return false;
    }
    // Key table: main-thread TLS slot 0, +0x30.
    const uint32_t tid = main_thread_id();
    const uintptr_t teb = tid ? teb_of(tid) : 0;
    const uintptr_t tls = teb ? rp(teb + 0x58) : 0;
    const uintptr_t slot0 = tls ? rp(tls) : 0;
    if (!slot0) {
        *why = "keys: main-thread TLS slot 0 not readable";
        return false;
    }
    r.keys = slot0 + 0x30;
    g_refs = r;
    g_resolved = true;
    return true;
}

bool engine_validate(std::string* why)
{
    std::vector<uintptr_t> keys(static_cast<size_t>(g_refs.mask) + 1);
    if (!rd_raw(g_refs.keys, keys.data(), keys.size() * sizeof(uintptr_t))) {
        *why = "the key table is not readable";
        return false;
    }
    g_keys = std::move(keys);
    g_names.clear();
    g_name_have.clear();
    const std::string* none = name_at(0);
    if (!none || *none != "None") {
        *why = none ? "GNames[0] is '" + *none + "', not 'None'" : "GNames does not decode";
        g_keys.clear();
        return false;
    }
    const int32_t n = obj_count();
    if (n <= 0) {
        *why = "GObjects has no entries";
        g_keys.clear();
        return false;
    }
    for (int32_t i = 0; i < std::min(n, 64); ++i) {
        const uintptr_t o = obj_at(i);
        if (o && looks_like_object(o))
            return true;
    }
    *why = "GObjects does not decode";
    g_keys.clear();
    return false;
}

void* find_object(const char* full)
{
    if (!full || g_keys.empty())
        return nullptr;
    std::string wanted = lower(full);
    while (!wanted.empty() && wanted.back() == ' ')
        wanted.pop_back();
    const size_t sp = wanted.find(' ');
    const std::string path = sp == std::string::npos ? wanted : wanted.substr(sp + 1);
    const size_t dot = path.rfind('.');
    const std::string shrt = dot == std::string::npos ? path : path.substr(dot + 1);
    const int32_t n = obj_count();
    std::string name, fullname;
    for (int32_t i = 0; i < n; ++i) {
        const uintptr_t o = obj_at(i);
        if (!o || !obj_name(o, name) || lower(name) != shrt)
            continue;
        if (full_name(o, fullname) && lower(fullname) == wanted)
            return reinterpret_cast<void*>(o);
    }
    return nullptr;
}

void* find_class(const char* path)
{
    if (!path || g_keys.empty())
        return nullptr;
    const std::string key = lower(path);
    if (auto it = g_classes.find(key); it != g_classes.end())
        return reinterpret_cast<void*>(it->second);
    if (g_missing_classes.count(key))
        return nullptr;
    const size_t dot = key.rfind('.');
    const std::string shrt = dot == std::string::npos ? key : key.substr(dot + 1);
    const int32_t n = obj_count();
    std::string name, cn, p;
    for (int32_t i = 0; i < n; ++i) {
        const uintptr_t o = obj_at(i);
        if (!o || !obj_name(o, name) || lower(name) != shrt)
            continue;
        if (!cls_name(o, cn) || cn != "Class")
            continue;
        if (obj_path(o, p) && lower(p) == key) {
            g_classes[key] = o;
            return reinterpret_cast<void*>(o);
        }
    }
    g_missing_classes.insert(key);
    return nullptr;
}

void* engine()
{
    if (g_keys.empty() || !g_refs.gengine)
        return nullptr;
    const uintptr_t e = rp(g_refs.gengine);
    return e && looks_like_object(e) ? reinterpret_cast<void*>(e) : nullptr;
}

void* local_player()
{
    const uintptr_t e = reinterpret_cast<uintptr_t>(engine());
    if (!e)
        return nullptr;
    Prop players;
    if (!find_prop(cls_of(e), "gameplayers", players))
        return nullptr;
    const uintptr_t header = e + players.offset;
    int32_t count = 0;
    if (!rd(header + kTArrayCount, count) || count <= 0)
        return nullptr;
    const uintptr_t data = rp(header);
    const uintptr_t player = data ? rp(data) : 0;
    if (!player || !readable_header(player))
        return nullptr;
    Prop actor;
    if (!find_prop(cls_of(player), "actor", actor))
        return nullptr;
    const uintptr_t pc = rp(player + actor.offset);
    return pc && looks_like_object(pc) ? reinterpret_cast<void*>(pc) : nullptr;
}

size_t object_name(void* obj, char* buf, size_t cap)
{
    std::string s;
    if (!is_live(reinterpret_cast<uintptr_t>(obj)) || !full_name(reinterpret_cast<uintptr_t>(obj), s))
        return 0;
    return copy_out(s, buf, cap);
}

int field(void* class_or_object, const char* name, TempestField* out)
{
    const uintptr_t p = reinterpret_cast<uintptr_t>(class_or_object);
    if (!p || !name || !out || g_keys.empty() || !readable_header(p))
        return 0;
    std::string own;
    cls_name(p, own);
    const bool is_struct = own == "Class" || own == "ScriptStruct" || own == "Function" || own == "State";
    const uintptr_t strct = is_struct ? p : (cls_of(p) ? cls_of(p) : p);
    Prop prop;
    if (!find_prop(strct, lower(name), prop))
        return 0;
    std::memset(out, 0, sizeof *out);
    out->offset = prop.offset;
    out->element_size = prop.elem;
    out->array_dim = prop.dim;
    out->flags = prop.flags;
    const char* label = kind_label(prop.class_name);
    out->bit_mask = label && std::strcmp(label, "bool") == 0 ? static_cast<uint32_t>(prop.ext & 0xFFFFFFFFu) : 0;
    const std::string kind = label ? label : lower(prop.class_name.substr(0, prop.class_name.size() - 8));
    std::snprintf(out->kind, sizeof out->kind, "%s", kind.c_str());
    return 1;
}

size_t object_count()
{
    return g_keys.empty() ? 0 : static_cast<size_t>(std::max(obj_count(), 0));
}

void* object_at(size_t index)
{
    if (g_keys.empty() || index > 0x7FFFFFFF)
        return nullptr;
    return reinterpret_cast<void*>(obj_at(static_cast<int32_t>(index)));
}

void* class_of(void* obj)
{
    const uintptr_t p = reinterpret_cast<uintptr_t>(obj);
    return is_live(p) ? reinterpret_cast<void*>(cls_of(p)) : nullptr;
}

void* outer_of(void* obj)
{
    const uintptr_t p = reinterpret_cast<uintptr_t>(obj);
    return is_live(p) ? reinterpret_cast<void*>(rp(p + kObjOuter)) : nullptr;
}

int is_a(void* obj, void* cls)
{
    const uintptr_t p = reinterpret_cast<uintptr_t>(obj);
    return cls && is_live(p) && inherits(p, reinterpret_cast<uintptr_t>(cls)) ? 1 : 0;
}

size_t leaf_name(void* obj, char* buf, size_t cap)
{
    const uintptr_t p = reinterpret_cast<uintptr_t>(obj);
    std::string s;
    if (!is_live(p) || !obj_name(p, s))
        return 0;
    return copy_out(s, buf, cap);
}

int32_t name_index(const char* text)
{
    if (!text || g_keys.empty())
        return -1;
    if (!g_name_lookup_built) {
        const int32_t n = name_count();
        g_name_lookup.reserve(static_cast<size_t>(std::max(n, 0)));
        for (int32_t i = 0; i < n; ++i)
            if (const std::string* s = name_at(i))
                g_name_lookup.emplace(lower(*s), i);
        g_name_lookup_built = true;
    }
    auto it = g_name_lookup.find(lower(text));
    return it == g_name_lookup.end() ? -1 : it->second;
}

size_t name_text(int32_t index, char* buf, size_t cap)
{
    if (g_keys.empty() || index < 0 || index >= name_count())
        return 0;
    const std::string* s = name_at(index);
    return s ? copy_out(*s, buf, cap) : 0;
}

void* find_function(void* class_or_object, const char* name)
{
    const uintptr_t p = reinterpret_cast<uintptr_t>(class_or_object);
    if (!name || !*name || !is_live(p))
        return nullptr;
    std::string cn;
    const uintptr_t cls = cls_name(p, cn) && cn == "Class" ? p : cls_of(p);
    return cls ? reinterpret_cast<void*>(find_func(cls, lower(name))) : nullptr;
}

int call_function(void* obj, void* ufunction, void* params)
{
    if (!obj || !ufunction || !g_refs.process_event)
        return 0;
    process_event_original()(obj, ufunction, params, nullptr);
    return 1;
}

int call(void* obj, const char* function, void* params)
{
    const uintptr_t p = reinterpret_cast<uintptr_t>(obj);
    if (!p || !function || !g_refs.process_event || !readable_header(p))
        return 0;
    const uintptr_t fn = find_func(cls_of(p), lower(function));
    return fn ? call_function(obj, reinterpret_cast<void*>(fn), params) : 0;
}

} // namespace sa
