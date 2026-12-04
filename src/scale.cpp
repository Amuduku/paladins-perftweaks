// Live engine system settings: the "scale" console command and the API under the
// Performance panel.
//
// The shipping build strips UE3's own SCALE exec, but everything it used is still
// in the image (Paladins.exe RVAs, checked against their prologues before use):
//   GSystemSettings          0x3993BE0  FSystemSettings, its FSystemSettingsData at +0
//   settings table           0x371A210  0x83 entries of 0x2C bytes:
//                                       +0x00 u32 type (2 int, 4 float, 5 UBOOL)
//                                       +0x08 const wchar_t* name
//                                       +0x10 void* value (a field of GSystemSettings)
//                                       +0x20 const wchar_t* description
//   texture limits           0x3995F04  the data ApplyNewSettings checks texture groups
//                                       against on cooked content (+0xE4 groups)
//   FSystemSettingsData copy 0x3C5100   (this = dst, src)
//   ApplyNewSettings         0x3CBC10   (this = &GSystemSettings, const Data&, UBOOL bWriteToIni)
//   SaveToIni                0x3E3F30   (this = &GSystemSettings)
//   appFree                  0x154640
// This is the game's own options path (TgClient video menu): copy the live data,
// edit the copy, ApplyNewSettings(copy), free the copy's one TArray (+0x668).
// ApplyNewSettings flushes rendering, swaps the data in and reattaches whatever the
// change needs. Game thread only, never from inside an overlay frame.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include "scale.h"

#include "api.h"

#include <windows.h>

#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

constexpr uintptr_t kGSystemSettings = 0x3993BE0;
constexpr uintptr_t kTexLimits = 0x3995F04;
constexpr uintptr_t kTable = 0x371A210;
constexpr int kTableCount = 0x83;
constexpr size_t kEntrySize = 0x2C;
constexpr uintptr_t kCopyRva = 0x3C5100;
constexpr uintptr_t kApplyRva = 0x3CBC10;
constexpr uintptr_t kSaveRva = 0x3E3F30;
constexpr uintptr_t kFreeRva = 0x154640;
constexpr size_t kArrayOff = 0x668; // the copy's TArray, freed after the apply
constexpr size_t kDataBytes = 0x678;
static_assert(kScaleDataBytes == kArrayOff, "settings end at the TArray");
static_assert(kScaleTexBase + kScaleTexCount * kScaleTexStride <= kArrayOff, "texture groups overlap the TArray");

const uint8_t kCopyPro[] = {0x48, 0x89, 0x4c, 0x24, 0x08, 0x57, 0x48, 0x83, 0xec, 0x30};
const uint8_t kApplyPro[] = {0x40, 0x55, 0x56, 0x57, 0x48, 0x81, 0xec, 0xc0, 0x06, 0x00, 0x00};
const uint8_t kSavePro[] = {0x40, 0x53, 0x48, 0x83, 0xec, 0x40, 0x48, 0xc7, 0x44, 0x24, 0x20, 0xfe};
const uint8_t kFreePro[] = {0x40, 0x53, 0x48, 0x83, 0xec, 0x20, 0x48, 0x8b, 0xd9};

// Display mode and version keys: a live change would recreate the swapchain under
// the overlay (and Anubis) or confuse the settings migration. Use the video menu.
const char* const kBlocked[] = {"ResX",    "ResY",        "Fullscreen",      "FullscreenWindowed", "Borderless",
                                "UseDX11", "AllowOpenGL", "SettingsVersion", "GameSettingsVersion"};

const char* const kTexGroups[kScaleTexCount] = {
    "World",             "WorldNormalMap",        "WorldSpecular",      "Character",        "CharacterNormalMap",
    "CharacterSpecular", "Weapon",                "WeaponNormalMap",    "WeaponSpecular",   "Vehicle",
    "VehicleNormalMap",  "VehicleSpecular",       "Cinematic",          "Effects",          "EffectsNotFiltered",
    "Skybox",            "UI",                    "Lightmap",           "RenderTarget",     "MobileFlattened",
    "ProcBuilding_Face", "ProcBuilding_LightMap", "Shadowmap",          "ColorLookupTable", "Terrain_Heightmap",
    "Terrain_Weightmap", "ImageBasedReflection",  "Bokeh",              "NPC",              "NPCNormalMap",
    "NPCSpecular",       "WorldDetail",           "TitleScreenPreview", "UIStreamable"};

using CopyFn = void*(__fastcall*)(void* dst, const void* src);
using ApplyFn = void(__fastcall*)(void* self, const void* data, uint32_t write_ini);
using SaveFn = void(__fastcall*)(void* self);
using FreeFn = void(__fastcall*)(void* p);

struct Engine {
    bool ready = false;
    uint8_t* g = nullptr;
    uint8_t* limits = nullptr;
    CopyFn copy = nullptr;
    ApplyFn apply = nullptr;
    SaveFn save = nullptr;
    FreeFn free = nullptr;
    std::vector<ScaleSetting> settings;
};
Engine g_e;
std::string g_init_error;

bool ieq(const char* a, const char* b)
{
    return _stricmp(a, b) == 0;
}

// ------------------------------------------------------------------ SEH helpers

int read_raw(const void* src, void* dst, size_t n)
{
    __try {
        std::memcpy(dst, src, n);
        return 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

// The copy, the apply and the free in one guarded frame (POD only in here).
alignas(16) uint8_t g_buf[0x800];
static_assert(sizeof g_buf >= kDataBytes, "copy buffer smaller than FSystemSettingsData");

uint32_t apply_raw(const ScaleChange* ch, int n, uint32_t write_ini)
{
    __try {
        std::memset(g_buf, 0, sizeof g_buf);
        g_e.copy(g_buf, g_e.g);
        for (int i = 0; i < n; ++i)
            std::memcpy(g_buf + ch[i].off, &ch[i].bits, 4);
        g_e.apply(g_e.g, g_buf, write_ini);
        void* arr = nullptr;
        std::memcpy(&arr, g_buf + kArrayOff, sizeof arr);
        if (arr)
            g_e.free(arr);
        return 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return GetExceptionCode();
    }
}

uint32_t save_raw()
{
    __try {
        g_e.save(g_e.g);
        return 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return GetExceptionCode();
    }
}

// ------------------------------------------------------------------ init

bool prologue_ok(uint8_t* base, uintptr_t rva, const uint8_t* want, size_t n, const char* what)
{
    uint8_t got[16] = {};
    if (!read_raw(base + rva, got, n) || std::memcmp(got, want, n) != 0) {
        g_init_error = std::string(what) + " prologue mismatch (game patched?)";
        return false;
    }
    return true;
}

std::string read_wide(const wchar_t* p, size_t max_chars)
{
    std::string out;
    if (!p)
        return out;
    std::vector<wchar_t> w(max_chars + 1, 0);
    // A string may end right before an unmapped page: read in shrinking chunks.
    size_t n = max_chars;
    while (n > 0 && !read_raw(p, w.data(), n * sizeof(wchar_t)))
        n /= 2;
    for (size_t k = 0; k < n && w[k]; ++k)
        out += w[k] < 0x80 ? static_cast<char>(w[k]) : '?';
    return out;
}

bool init()
{
    if (g_e.ready)
        return true;
    auto* base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    if (!prologue_ok(base, kCopyRva, kCopyPro, sizeof kCopyPro, "FSystemSettingsData copy") ||
        !prologue_ok(base, kApplyRva, kApplyPro, sizeof kApplyPro, "ApplyNewSettings") ||
        !prologue_ok(base, kSaveRva, kSavePro, sizeof kSavePro, "SaveToIni") ||
        !prologue_ok(base, kFreeRva, kFreePro, sizeof kFreePro, "appFree"))
        return false;
    uint8_t* g = base + kGSystemSettings;
    std::vector<ScaleSetting> list;
    for (int i = 0; i < kTableCount; ++i) {
        uint8_t e[kEntrySize];
        if (!read_raw(base + kTable + i * kEntrySize, e, sizeof e)) {
            g_init_error = "settings table unreadable";
            return false;
        }
        uint32_t type;
        const wchar_t* wname;
        uint8_t* value;
        const wchar_t* wdesc;
        std::memcpy(&type, e, 4);
        std::memcpy(&wname, e + 8, 8);
        std::memcpy(&value, e + 0x10, 8);
        std::memcpy(&wdesc, e + 0x20, 8);
        if (value < g || value + 4 > g + kArrayOff ||
            (type != kScaleInt && type != kScaleFloat && type != kScaleBool)) {
            g_init_error = "settings table entry " + std::to_string(i) + " does not fit (game patched?)";
            return false;
        }
        ScaleSetting s;
        s.name = read_wide(wname, 63);
        s.desc = read_wide(wdesc, 300);
        s.type = type;
        s.off = static_cast<uint32_t>(value - g);
        s.blocked = false;
        for (const char* b : kBlocked)
            s.blocked |= ieq(s.name.c_str(), b);
        if (s.name.empty()) {
            g_init_error = "settings name unreadable";
            return false;
        }
        list.push_back(std::move(s));
    }
    if (list.empty() || list[0].name != "StaticDecals") {
        g_init_error = "settings table does not start with StaticDecals (game patched?)";
        return false;
    }
    g_e.g = g;
    g_e.limits = base + kTexLimits;
    g_e.copy = reinterpret_cast<CopyFn>(base + kCopyRva);
    g_e.apply = reinterpret_cast<ApplyFn>(base + kApplyRva);
    g_e.save = reinterpret_cast<SaveFn>(base + kSaveRva);
    g_e.free = reinterpret_cast<FreeFn>(base + kFreeRva);
    g_e.settings = std::move(list);
    g_e.ready = true;
    logf("scale: %d system settings", static_cast<int>(g_e.settings.size()));
    return true;
}

// ------------------------------------------------------------------ parsing

const ScaleSetting* find(const std::string& name)
{
    for (const ScaleSetting& s : g_e.settings)
        if (ieq(s.name.c_str(), name.c_str()))
            return &s;
    return nullptr;
}

std::string trim(std::string s)
{
    size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a])))
        ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1])))
        --b;
    return s.substr(a, b - a);
}

// The value as the 32 bits the field holds; false when it does not parse.
bool encode(const ScaleSetting& s, std::string v, uint32_t* bits)
{
    v = trim(v);
    if (!v.empty() && v.back() == ';') // the pasted ini has "...IterCount=9;"
        v.pop_back();
    if (v.empty())
        return false;
    char* end = nullptr;
    if (s.type == kScaleBool) {
        if (ieq(v.c_str(), "true") || ieq(v.c_str(), "on") || ieq(v.c_str(), "yes") || v == "1")
            *bits = 1;
        else if (ieq(v.c_str(), "false") || ieq(v.c_str(), "off") || ieq(v.c_str(), "no") || v == "0")
            *bits = 0;
        else
            return false;
        return true;
    }
    if (s.type == kScaleInt) {
        const long n = std::strtol(v.c_str(), &end, 0);
        if (*end)
            return false;
        const int32_t i = static_cast<int32_t>(n);
        std::memcpy(bits, &i, 4);
        return true;
    }
    if (!v.empty() && (v.back() == 'f' || v.back() == 'F'))
        v.pop_back();
    const float f = std::strtof(v.c_str(), &end);
    if (*end)
        return false;
    std::memcpy(bits, &f, 4);
    return true;
}

std::string render(const ScaleSetting& s)
{
    uint32_t bits = 0;
    if (!read_raw(g_e.g + s.off, &bits, 4))
        return "?";
    char buf[48];
    if (s.type == kScaleBool)
        return bits ? "true" : "false";
    if (s.type == kScaleInt) {
        int32_t i;
        std::memcpy(&i, &bits, 4);
        std::snprintf(buf, sizeof buf, "%d", i);
    } else {
        float f;
        std::memcpy(&f, &bits, 4);
        std::snprintf(buf, sizeof buf, "%g", f);
    }
    return buf;
}

struct Batch {
    std::vector<ScaleChange> changes;
    std::vector<std::string> unknown, bad, skipped;
};

void put(Batch& b, uint32_t off, uint32_t bits)
{
    for (ScaleChange& c : b.changes)
        if (c.off == off) {
            c.bits = bits;
            return;
        }
    b.changes.push_back({off, bits});
}

void add(Batch& b, const std::string& key, const std::string& value)
{
    const ScaleSetting* s = find(trim(key));
    if (!s) {
        b.unknown.push_back(trim(key));
        return;
    }
    if (s->blocked) {
        b.skipped.push_back(s->name);
        return;
    }
    uint32_t bits = 0;
    if (!encode(*s, value, &bits)) {
        b.bad.push_back(s->name + "=" + trim(value));
        return;
    }
    put(b, s->off, bits);
}

std::string join(const std::vector<std::string>& v, size_t max)
{
    std::string out;
    for (size_t i = 0; i < v.size() && i < max; ++i)
        out += (i ? ", " : "") + v[i];
    if (v.size() > max)
        out += ", +" + std::to_string(v.size() - max) + " more";
    return out;
}

std::string run(Batch& b, bool write_ini)
{
    std::string out;
    if (!b.changes.empty()) {
        const std::string err = scale_apply(b.changes.data(), static_cast<int>(b.changes.size()), write_ini);
        if (!err.empty())
            return err;
        out = "applied " + std::to_string(b.changes.size()) + (write_ini ? " (saved to ini)" : " (live only)");
    } else {
        out = "nothing to apply";
    }
    if (!b.skipped.empty())
        out += " | skipped (video menu only): " + join(b.skipped, 12);
    if (!b.bad.empty())
        out += " | bad value: " + join(b.bad, 12);
    if (!b.unknown.empty())
        out += " | unknown: " + join(b.unknown, 12);
    logf("scale: %s", out.c_str());
    return out;
}

std::vector<std::string> words(const char* rest)
{
    std::vector<std::string> w;
    std::string cur;
    for (const char* p = rest ? rest : ""; *p; ++p) {
        if (std::isspace(static_cast<unsigned char>(*p))) {
            if (!cur.empty())
                w.push_back(cur), cur.clear();
        } else {
            cur += *p;
        }
    }
    if (!cur.empty())
        w.push_back(cur);
    return w;
}

// "a=1 b=2" or "a 1 b 2" (or mixed).
void parse_pairs(Batch& b, const std::vector<std::string>& w, size_t from)
{
    for (size_t i = from; i < w.size(); ++i) {
        const size_t eq = w[i].find('=');
        if (eq != std::string::npos) {
            add(b, w[i].substr(0, eq), w[i].substr(eq + 1));
        } else if (i + 1 < w.size()) {
            add(b, w[i], w[i + 1]);
            ++i;
        } else {
            b.bad.push_back(w[i] + " (no value)");
        }
    }
}

// The [SystemSettings] section of a UE3 ini (other sections are ignored).
bool parse_ini(Batch& b, const std::string& path, std::string* err)
{
    FILE* f = nullptr;
    if (fopen_s(&f, path.c_str(), "rb") != 0 || !f) {
        *err = "cannot open " + path;
        return false;
    }
    std::string section, line;
    bool seen = false;
    int c;
    auto flush = [&] {
        std::string l = trim(line);
        line.clear();
        if (l.empty() || l[0] == ';' || l[0] == '#')
            return;
        if (l.front() == '[' && l.back() == ']') {
            section = l.substr(1, l.size() - 2);
            seen |= ieq(section.c_str(), "SystemSettings");
            return;
        }
        if (!ieq(section.c_str(), "SystemSettings"))
            return;
        const size_t eq = l.find('=');
        if (eq == std::string::npos)
            return;
        const std::string key = trim(l.substr(0, eq));
        if (_strnicmp(key.c_str(), "TEXTUREGROUP_", 13) == 0)
            return; // UE3 ini syntax for groups; use "scale tex" / the panel
        add(b, key, l.substr(eq + 1));
    };
    while ((c = std::fgetc(f)) != EOF) {
        if (c == '\n')
            flush();
        else if (c != '\r')
            line += static_cast<char>(c);
    }
    flush();
    std::fclose(f);
    if (!seen) {
        *err = "no [SystemSettings] section in " + path;
        return false;
    }
    return true;
}

std::string resolve_path(std::string p)
{
    if (p.size() >= 2 && p.front() == '"' && p.back() == '"')
        p = p.substr(1, p.size() - 2);
    const bool absolute = (p.size() > 1 && p[1] == ':') || (!p.empty() && (p[0] == '\\' || p[0] == '/'));
    if (absolute)
        return p;
    const char* dir = g_api->mod_dir(g_mod);
    return std::string(dir ? dir : ".") + "\\" + p;
}

// ------------------------------------------------------------------ textures

bool tex_read(int i, int32_t v[5])
{
    return read_raw(g_e.g + kScaleTexBase + i * kScaleTexStride, v, 5 * sizeof(int32_t)) != 0;
}

int size_of(int32_t mips)
{
    return mips >= 0 && mips < 31 ? 1 << mips : -1;
}

std::string tex_dump()
{
    std::string out;
    for (int i = 0; i < kScaleTexCount; ++i) {
        int32_t v[5];
        if (!tex_read(i, v))
            return "texture groups unreadable";
        char b[128];
        std::snprintf(b, sizeof b, "%s%s=%d..%d(pack %d) bias %d", i ? " | " : "", kTexGroups[i], size_of(v[0]),
                      size_of(v[1]), size_of(v[2]), v[3]);
        out += b;
    }
    logf("scale tex: %s", out.c_str());
    return out;
}

// Only ever lowers the caps: a group above its game limit would reset them all.
std::string tex_cap(const std::string& size_s, bool all)
{
    char* end = nullptr;
    const long size = std::strtol(size_s.c_str(), &end, 10);
    if (*end || size < 1 || size > 8192 || (size & (size - 1)))
        return "scale tex <size>: a power of two from 1 to 8192";
    int32_t mips = 0;
    while ((1L << mips) < size)
        ++mips;
    Batch b;
    int capped = 0;
    for (int i = 0; i < kScaleTexCount; ++i) {
        if (!all && scale_tex_spared(i))
            continue;
        int32_t v[5];
        if (!tex_read(i, v))
            return "texture groups unreadable";
        const uint32_t base = kScaleTexBase + i * kScaleTexStride;
        bool any = false;
        for (int k = 0; k < 3; ++k) {
            if (v[k] > mips) {
                put(b, base + 4u * k, static_cast<uint32_t>(mips));
                any = true;
            }
        }
        capped += any;
    }
    std::string out = run(b, false);
    return out + " | " + std::to_string(capped) + " texture groups capped at " + std::to_string(size) + "x" +
           std::to_string(size) + (all ? "" : " (UI, UIStreamable, RenderTarget, ColorLookupTable spared; add 'all')");
}

// ------------------------------------------------------------------ the command

const char kUsage[] = "scale get <name> | scale list [filter] | scale set <name> <value> [...] (or name=value) | "
                      "scale ini <file> (its [SystemSettings], path relative to the mod folder) | scale save "
                      "(write the live settings to ChaosSystemSettings.ini) | scale tex [<size> [all]] (show / cap "
                      "texture groups) | the Performance panel: F7 or 'perf'";

std::string lower(std::string s)
{
    for (char& ch : s)
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return s;
}

std::string handle(const char* rest)
{
    const std::vector<std::string> w = words(rest);
    if (w.empty() || ieq(w[0].c_str(), "help"))
        return kUsage;
    if (!init())
        return "scale unavailable: " + g_init_error;
    const std::string& sub = w[0];
    if (ieq(sub.c_str(), "get")) {
        if (w.size() < 2)
            return "scale get <name>";
        std::string out;
        for (size_t i = 1; i < w.size(); ++i) {
            const ScaleSetting* s = find(w[i]);
            out += (i > 1 ? " | " : "") + (s ? s->name + "=" + render(*s) : w[i] + ": unknown");
        }
        return out;
    }
    if (ieq(sub.c_str(), "list")) {
        const std::string filter = w.size() > 1 ? lower(w[1]) : "";
        std::string line;
        int n = 0;
        for (const ScaleSetting& s : g_e.settings) {
            if (!filter.empty() && lower(s.name).find(filter) == std::string::npos)
                continue;
            line += (n++ ? " " : "") + s.name + "=" + render(s);
        }
        logf("scale list: %s", line.c_str());
        return line.empty() ? "no match" : line;
    }
    if (ieq(sub.c_str(), "set")) {
        Batch b;
        parse_pairs(b, w, 1);
        return run(b, false);
    }
    if (ieq(sub.c_str(), "ini")) {
        if (w.size() < 2)
            return "scale ini <file>";
        std::string joined = w[1];
        for (size_t i = 2; i < w.size(); ++i)
            joined += " " + w[i];
        const std::string path = resolve_path(joined);
        Batch b;
        std::string err;
        if (!parse_ini(b, path, &err))
            return "scale ini: " + err;
        return run(b, false);
    }
    if (ieq(sub.c_str(), "tex")) {
        if (w.size() < 2)
            return tex_dump();
        return tex_cap(w[1], w.size() > 2 && ieq(w[2].c_str(), "all"));
    }
    if (ieq(sub.c_str(), "save")) {
        const std::string err = scale_save();
        return err.empty() ? "saved the live settings to ChaosSystemSettings.ini" : err;
    }
    // "scale <name> <value>" shorthand.
    Batch b;
    parse_pairs(b, w, 0);
    return run(b, false);
}

void on_scale(void*, void*, const char* rest, char* reply, size_t cap)
{
    try {
        const std::string out = handle(rest);
        if (cap) {
            const size_t n = out.size() < cap - 1 ? out.size() : cap - 1;
            std::memcpy(reply, out.data(), n);
            reply[n] = '\0';
        }
    } catch (...) {
        if (cap)
            std::snprintf(reply, cap, "scale: internal error");
    }
}

} // namespace

bool scale_register()
{
    return g_api->command(g_mod, "scale", on_scale, nullptr,
                          "live engine system settings: scale get|list|set|ini|tex|save") != 0;
}

bool scale_ready(std::string* why)
{
    if (init())
        return true;
    if (why)
        *why = g_init_error;
    return false;
}

const std::vector<ScaleSetting>& scale_settings()
{
    return g_e.settings;
}

const char* scale_tex_name(int i)
{
    return i >= 0 && i < kScaleTexCount ? kTexGroups[i] : "?";
}

bool scale_tex_spared(int i)
{
    const char* n = scale_tex_name(i);
    return ieq(n, "UI") || ieq(n, "UIStreamable") || ieq(n, "RenderTarget") || ieq(n, "ColorLookupTable");
}

bool scale_snapshot(uint8_t* out)
{
    return g_e.ready && read_raw(g_e.g, out, kScaleDataBytes) != 0;
}

bool scale_tex_limits(int32_t max_mips[kScaleTexCount], int32_t min_bias[kScaleTexCount])
{
    if (!g_e.ready)
        return false;
    for (int i = 0; i < kScaleTexCount; ++i) {
        int32_t lim[5], cur[5];
        if (!read_raw(g_e.limits + kScaleTexBase + i * kScaleTexStride, lim, sizeof lim) || !tex_read(i, cur))
            return false;
        // Sane mip counts and a live value inside its limit (else the game would
        // already have reset it): otherwise this is not the table we think it is.
        if (lim[1] < 0 || lim[1] > 14 || lim[0] < 0 || lim[0] > 14 || lim[3] < -16 || lim[3] > 16 || cur[1] > lim[1] ||
            cur[3] < lim[3])
            return false;
        max_mips[i] = lim[1];
        min_bias[i] = lim[3];
    }
    return true;
}

std::string scale_apply(const ScaleChange* changes, int n, bool write_ini)
{
    if (!init())
        return "scale unavailable: " + g_init_error;
    for (int i = 0; i < n; ++i)
        if (changes[i].off % 4 || changes[i].off + 4 > kArrayOff)
            return "bad setting offset";
    const uint32_t code = apply_raw(changes, n, write_ini ? 1u : 0u);
    if (code) {
        char m[96];
        std::snprintf(m, sizeof m, "ApplyNewSettings faulted (0x%08X)", code);
        logf("scale: %s", m);
        return m;
    }
    return "";
}

std::string scale_save()
{
    if (!init())
        return "scale unavailable: " + g_init_error;
    const uint32_t code = save_raw();
    if (code) {
        char m[64];
        std::snprintf(m, sizeof m, "SaveToIni faulted (0x%08X)", code);
        return m;
    }
    logf("scale: saved to ini");
    return "";
}
