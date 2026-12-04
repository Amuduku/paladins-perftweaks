// Live engine system settings (GSystemSettings): the "scale" console command and the
// API the Performance panel (perf_panel.cpp) is built on. See scale.cpp.
// Game thread only.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

// Setting types as the game's settings table stores them.
constexpr uint32_t kScaleInt = 2;
constexpr uint32_t kScaleFloat = 4;
constexpr uint32_t kScaleBool = 5; // UBOOL, 32 bits

// FSystemSettingsData below its one TArray: every setting and the texture groups.
constexpr size_t kScaleDataBytes = 0x668;

// Texture LOD groups: data + 0xE4, 34 x 0x20 bytes in TEXTUREGROUP order. Per group:
// +0 MinLODMipCount, +4 MaxLODMipCount, +8 MaxLODMipCount (texture pack), +0xC LODBias,
// +0x10 LODBias (texture pack), +0x14 filter, +0x18 NumStreamedMips, +0x1C MipGenSettings.
// Mip counts are log2(size).
constexpr int kScaleTexCount = 34;
constexpr uint32_t kScaleTexBase = 0xE4;
constexpr uint32_t kScaleTexStride = 0x20;
constexpr uint32_t kTexMin = 0x0, kTexMax = 0x4, kTexPackMax = 0x8, kTexBias = 0xC;

struct ScaleSetting {
    std::string name;
    std::string desc; // the game's own description
    uint32_t type;
    uint32_t off; // in the data
    bool blocked; // display mode / version keys: never changed live
};

struct ScaleChange {
    uint32_t off;
    uint32_t bits;
};

bool scale_register();

// One-time init (prologue checks, settings table). False with the reason.
bool scale_ready(std::string* why);
const std::vector<ScaleSetting>& scale_settings();
const char* scale_tex_name(int i);
// UI, UIStreamable, RenderTarget, ColorLookupTable: HUD, crosshair, menus, grading.
bool scale_tex_spared(int i);

// kScaleDataBytes of the live data.
bool scale_snapshot(uint8_t* out);
// The game's per-group texture limits (cooked content): ApplyNewSettings resets every
// group to the defaults when one's MaxLODMipCount rises above max_mips[i] or its LODBias
// drops below min_bias[i]. False when that table does not look sane on this build.
bool scale_tex_limits(int32_t max_mips[kScaleTexCount], int32_t min_bias[kScaleTexCount]);

// One ApplyNewSettings with these words changed. "" on success, else the error.
std::string scale_apply(const ScaleChange* changes, int n, bool write_ini);
// SaveToIni: the live settings into ChaosSystemSettings.ini. "" on success.
std::string scale_save();
