// The performance catalog: every knob found in Paladins.exe (build 0x679BFE80), by source.
//
// Sys     the 131 FSystemSettings fields (scale.cpp: the game's own settings table,
//         applied through ApplyNewSettings) - rendering, shadows, LOD, frame pacing.
// Global  engine globals the shipping build still toggles through hidden exec commands
//         or reads per frame: GUseFullyMultithreadedCulling (THREADEDCULLING), sprite
//         particle rendering (TOGGLESPRITEPARTICLES), GUseGradientAdjust, DestColorFix,
//         the velocity mask thresholds (SETVELOCITYMASKTHRESHOLD), GNearClippingPlane,
//         ForceSeparateTranslucencyInForeground and the static [TextureStreaming] globals.
// Stream  FStreamingManagerTexture members loaded from [TextureStreaming]: GStreamingManager
//         (0x39A2558) is the collection (LoadMapTimeLimit +0x28, managers TArray +0x10);
//         the texture manager is the entry whose vtable is 0x25F8290. Offsets from its
//         constructor (0x4B9310).
// Prop    every config UProperty (CPF_Config / CPF_GlobalConfig) of the engine classes
//         that hold performance settings, walked live from the class (UStruct::Children,
//         UField::Next) so nothing is missed: GameEngine/Engine, WindowsClient/Client,
//         GameViewportClient, WorldInfo, LocalPlayer, System, AudioDevice, Wwise device,
//         TgSpecialFxLightManager, TgChampionTickManager, DecalManager, a few on the PC.
// Ini     ChaosEngine.ini keys the C++ only reads at startup (GConfig 0x3855048,
//         GetBool/Int/Float 0x1298E0/0x12A710/0x12A350, SetBool/Int/Float
//         0x13AF70/0x13B120/0x13B1D0, Flush 0x128BB0, GEngineIni 0x385D970).
// Hardcoded RVAs are used only when the image's PE timestamp and size match the build
// they were taken from; otherwise only the reflection-based sources stay on.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include "perf_backend.h"

#include "api.h"
#include "scale.h"

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

constexpr uint32_t kBuildStamp = 0x679BFE80;
constexpr uint32_t kBuildImageSize = 0x4C0F000;

constexpr uintptr_t kGConfig = 0x3855048;
constexpr uintptr_t kGEngineIni = 0x385D970;
constexpr uintptr_t kGetBool = 0x1298E0, kGetInt = 0x12A710, kGetFloat = 0x12A350;
constexpr uintptr_t kSetBool = 0x13AF70, kSetInt = 0x13B120, kSetFloat = 0x13B1D0, kFlush = 0x128BB0;
constexpr uintptr_t kAppFree = 0x154640;
constexpr uintptr_t kGStreamingManager = 0x39A2558;
constexpr uintptr_t kTexStreamerVtbl = 0x25F8290;

const uint8_t kGetBoolPro[] = {0x4c, 0x8b, 0xdc, 0x57, 0x41, 0x56, 0x41, 0x57, 0x48, 0x83, 0xec, 0x50};
const uint8_t kGetIntPro[] = {0x40, 0x56, 0x48, 0x83, 0xec, 0x50, 0x48, 0xc7, 0x44, 0x24, 0x30, 0xfe};
const uint8_t kSetBoolPro[] = {0x41, 0x8b, 0xc1, 0x4c, 0x8d, 0x15};
const uint8_t kSetIntPro[] = {0x40, 0x53, 0x55, 0x56, 0x57, 0x48, 0x81, 0xec, 0x58, 0x08, 0x00, 0x00};
const uint8_t kSetFloatPro[] = {0x40, 0x53, 0x55, 0x56, 0x57, 0x41, 0x56, 0x48, 0x81, 0xec, 0x40, 0x08};
const uint8_t kFlushPro[] = {0x48, 0x8b, 0xc4, 0x57, 0x41, 0x56, 0x41, 0x57, 0x48, 0x81, 0xec, 0x80};
const uint8_t kFreePro[] = {0x40, 0x53, 0x48, 0x83, 0xec, 0x20, 0x48, 0x8b, 0xd9};

// UObject layout (x64 build, as the runtime's unreal/layout.rs).
constexpr size_t kUFieldNext = 0x60;
constexpr size_t kUStructSuper = 0x78;
constexpr size_t kUStructChildren = 0x80;
constexpr size_t kUPropFlags = 0x70;
constexpr uint64_t kCpfConfig = 0x4000;
constexpr uint64_t kCpfGlobalConfig = 0x40000;

using GetBoolFn = uint32_t(__fastcall*)(void*, const wchar_t*, const wchar_t*, uint32_t*, const wchar_t*);
using GetIntFn = uint32_t(__fastcall*)(void*, const wchar_t*, const wchar_t*, int32_t*, const wchar_t*);
using GetFloatFn = uint32_t(__fastcall*)(void*, const wchar_t*, const wchar_t*, float*, const wchar_t*);
using SetBoolFn = void(__fastcall*)(void*, const wchar_t*, const wchar_t*, uint32_t, const wchar_t*);
using SetIntFn = void(__fastcall*)(void*, const wchar_t*, const wchar_t*, int32_t, const wchar_t*);
using SetFloatFn = void(__fastcall*)(void*, const wchar_t*, const wchar_t*, float, const wchar_t*);
using FlushFn = void(__fastcall*)(void*, uint32_t, const wchar_t*);
using FreeFn = void(__fastcall*)(void*);

// ------------------------------------------------------------------ state

enum class Loc { Engine, Client, Viewport, Pc, World, LocalPlayer, Scan };

struct PropClass {
    const char* path;
    Loc loc;
    PerfTab tab;
    const char* const* allow; // nullptr: every config numeric property
    void* cls = nullptr;
    std::vector<void*> objs; // live instances first, then class defaults
    int live = 0;
};

const char* const kPcAllow[] = {"c_bAllowSpecialMaterialEffects", "MaxConcurrentHearSounds",
                                "m_bEnableUltimateAkEventUnocclusion", nullptr};

PropClass g_classes[] = {
    {"Engine.GameEngine", Loc::Engine, PerfTab::Engine, nullptr},
    {"WinDrv.WindowsClient", Loc::Client, PerfTab::Engine, nullptr},
    {"PlatformCommon.PComGameViewportClient", Loc::Viewport, PerfTab::Frame, nullptr},
    {"Engine.WorldInfo", Loc::World, PerfTab::Engine, nullptr},
    {"Engine.LocalPlayer", Loc::LocalPlayer, PerfTab::Engine, nullptr},
    {"Core.System", Loc::Scan, PerfTab::Engine, nullptr},
    {"Engine.AudioDevice", Loc::Scan, PerfTab::Effects, nullptr},
    {"AkAudio.AkAudioDevice", Loc::Scan, PerfTab::Effects, nullptr},
    {"TgGame.TgSpecialFxLightManager", Loc::Scan, PerfTab::Effects, nullptr},
    {"TgGame.TgChampionTickManager", Loc::Scan, PerfTab::Effects, nullptr},
    {"Engine.DecalManager", Loc::Scan, PerfTab::Effects, nullptr},
    {"TgGame.TgPlayerController", Loc::Pc, PerfTab::Effects, kPcAllow},
};
constexpr int kClassCount = sizeof g_classes / sizeof g_classes[0];

struct Backend {
    bool sys = false, build_ok = false, ini_ok = false, props = false;
    uint8_t* base = nullptr;
    std::string why;
    std::vector<PerfItem> items;
    ULONGLONG scanned_at = 0;
};
Backend g_b;

bool ieq(const char* a, const char* b)
{
    return _stricmp(a, b) == 0;
}

std::wstring widen(const std::string& s)
{
    return std::wstring(s.begin(), s.end());
}

// ------------------------------------------------------------------ SEH helpers

int rd(const void* p, void* out, size_t n)
{
    __try {
        std::memcpy(out, p, n);
        return 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

int wr(void* p, const void* in, size_t n)
{
    __try {
        std::memcpy(p, in, n);
        return 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

void* rdp(const void* p)
{
    void* v = nullptr;
    return rd(p, &v, sizeof v) ? v : nullptr;
}

bool code_is(uintptr_t rva, const uint8_t* want, size_t n)
{
    uint8_t got[16] = {};
    return rd(g_b.base + rva, got, n) && std::memcmp(got, want, n) == 0;
}

int ini_get_raw(uint32_t type, const wchar_t* sec, const wchar_t* key, void* out)
{
    __try {
        void* gc = rdp(g_b.base + kGConfig);
        if (!gc)
            return 0;
        if (type == kScaleBool)
            return reinterpret_cast<GetBoolFn>(g_b.base + kGetBool)(gc, sec, key, static_cast<uint32_t*>(out),
                                                                     reinterpret_cast<const wchar_t*>(g_b.base + kGEngineIni)) != 0;
        if (type == kScaleInt)
            return reinterpret_cast<GetIntFn>(g_b.base + kGetInt)(gc, sec, key, static_cast<int32_t*>(out),
                                                                   reinterpret_cast<const wchar_t*>(g_b.base + kGEngineIni)) != 0;
        return reinterpret_cast<GetFloatFn>(g_b.base + kGetFloat)(gc, sec, key, static_cast<float*>(out),
                                                                   reinterpret_cast<const wchar_t*>(g_b.base + kGEngineIni)) != 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

int ini_set_raw(uint32_t type, const wchar_t* sec, const wchar_t* key, uint32_t bits)
{
    __try {
        void* gc = rdp(g_b.base + kGConfig);
        if (!gc)
            return 0;
        const wchar_t* file = reinterpret_cast<const wchar_t*>(g_b.base + kGEngineIni);
        if (type == kScaleBool) {
            reinterpret_cast<SetBoolFn>(g_b.base + kSetBool)(gc, sec, key, bits ? 1u : 0u, file);
        } else if (type == kScaleInt) {
            int32_t v;
            std::memcpy(&v, &bits, 4);
            reinterpret_cast<SetIntFn>(g_b.base + kSetInt)(gc, sec, key, v, file);
        } else {
            float v;
            std::memcpy(&v, &bits, 4);
            reinterpret_cast<SetFloatFn>(g_b.base + kSetFloat)(gc, sec, key, v, file);
        }
        return 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

int ini_flush_raw()
{
    __try {
        void* gc = rdp(g_b.base + kGConfig);
        if (!gc)
            return 0;
        reinterpret_cast<FlushFn>(g_b.base + kFlush)(gc, 0, reinterpret_cast<const wchar_t*>(g_b.base + kGEngineIni));
        return 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

struct CallCtx {
    void* obj;
    void* fn;
    void* params;
    int ok;
};

void call_fn(void* p)
{
    auto* c = static_cast<CallCtx*>(p);
    c->ok = g_api->call_function(c->obj, c->fn, c->params);
}

bool guarded_call(void* obj, void* fn, void* params)
{
    CallCtx c{obj, fn, params, 0};
    uint32_t code = 0;
    return seh_call(call_fn, &c, &code) && c.ok;
}

// ------------------------------------------------------------------ catalog: Sys

struct NameTab {
    const char* name;
    PerfTab tab;
};

const NameTab kSysTabs[] = {
    // rendering features, lighting and post processing
    {"DynamicLights", PerfTab::Rendering}, {"CompositeDynamicLights", PerfTab::Rendering},
    {"SHSecondaryLighting", PerfTab::Rendering}, {"DirectionalLightmaps", PerfTab::Rendering},
    {"MotionBlur", PerfTab::Rendering}, {"MotionBlurPause", PerfTab::Rendering},
    {"MotionBlurSkinning", PerfTab::Rendering}, {"DepthOfField", PerfTab::Rendering},
    {"AmbientOcclusion", PerfTab::Rendering}, {"Bloom", PerfTab::Rendering}, {"bAllowLightShafts", PerfTab::Rendering},
    {"Distortion", PerfTab::Rendering}, {"FilteredDistortion", PerfTab::Rendering},
    {"DropParticleDistortion", PerfTab::Rendering}, {"bAllowDownsampledTranslucency", PerfTab::Rendering},
    {"LensFlares", PerfTab::Rendering}, {"FogVolumes", PerfTab::Rendering}, {"bAllowFog", PerfTab::Rendering},
    {"FloatingPointRenderTargets", PerfTab::Rendering}, {"AllowRadialBlur", PerfTab::Rendering},
    {"AllowSubsurfaceScattering", PerfTab::Rendering}, {"AllowImageReflections", PerfTab::Rendering},
    {"AllowImageReflectionShadowing", PerfTab::Rendering}, {"bAllowSeparateTranslucency", PerfTab::Rendering},
    {"bAllowPostprocessMLAA", PerfTab::Rendering}, {"FXAAQuality", PerfTab::Rendering},
    {"bAllowTemporalAA", PerfTab::Rendering}, {"TemporalAA_MinDepth", PerfTab::Rendering},
    {"TemporalAA_StartDepthVelocityScale", PerfTab::Rendering}, {"MaxFilterBlurSampleCount", PerfTab::Rendering},
    {"HighPrecisionGBuffers", PerfTab::Rendering}, {"bAllowHighQualityMaterials", PerfTab::Rendering},
    {"bUseLowQualMaterials", PerfTab::Rendering}, {"MaterialQualityLevel", PerfTab::Rendering},
    {"MaxMultiSamples", PerfTab::Rendering}, {"bAllowD3D9MSAA", PerfTab::Rendering},
    // detail and LOD
    {"DetailMode", PerfTab::Detail}, {"SkeletalMeshLODBias", PerfTab::Detail}, {"ParticleLODBias", PerfTab::Detail},
    {"StaticMeshLODBias", PerfTab::Detail}, {"SpeedTreeLODBias", PerfTab::Detail},
    {"MaxDrawDistanceScale", PerfTab::Detail}, {"MeshScreenPixelAreaThreshold", PerfTab::Detail},
    {"OctreeScreenPixelAreaThreshold", PerfTab::Detail}, {"StaticDecals", PerfTab::Detail},
    {"DynamicDecals", PerfTab::Detail}, {"UnbatchedDecals", PerfTab::Detail}, {"DecalCullDistanceScale", PerfTab::Detail},
    {"MaxActiveDecals", PerfTab::Detail}, {"SpeedTreeLeaves", PerfTab::Detail}, {"SpeedTreeFronds", PerfTab::Detail},
    {"SpeedTreeWind", PerfTab::Detail}, {"bAllowFracturedDamage", PerfTab::Detail},
    {"NumFracturedPartsScale", PerfTab::Detail}, {"FractureDirectSpawnChanceScale", PerfTab::Detail},
    {"FractureRadialSpawnChanceScale", PerfTab::Detail}, {"FractureCullDistanceScale", PerfTab::Detail},
    {"bAllowRagdolling", PerfTab::Detail}, {"TessellationAdaptivePixelsPerTriangle", PerfTab::Detail},
    {"AllowScreenDoorFade", PerfTab::Detail}, {"AllowScreenDoorLODFading", PerfTab::Detail},
    {"bAllowParticleSystemPerfBias", PerfTab::Detail}, {"bForceCPUAccessToGPUSkinVerts", PerfTab::Detail},
    {"bDisableSkeletalInstanceWeights", PerfTab::Detail},
    // textures
    {"MaxAnisotropy", PerfTab::Textures}, {"TexturePoolSize", PerfTab::Textures},
    {"OnlyStreamInTextures", PerfTab::Textures}, {"bAllowTexturePack", PerfTab::Textures},
    {"UseCinematicMipCalculations", PerfTab::Textures}, {"bUseSpectatorTextureSettings", PerfTab::Textures},
    {"SceneCaptureStreamingMultiplier", PerfTab::Textures},
    // frame pacing and display
    {"UseVsync", PerfTab::Frame}, {"VsyncPresentInterval", PerfTab::Frame}, {"bUseTripleBuffering", PerfTab::Frame},
    {"OneFrameThreadLag", PerfTab::Frame}, {"AllowDoubleRenderFrames", PerfTab::Frame},
    {"AllowPerFrameSleep", PerfTab::Frame}, {"AllowPerFrameYield", PerfTab::Frame},
    {"ScreenPercentage", PerfTab::Frame}, {"UpscaleScreenPercentage", PerfTab::Frame},
    {"bAllowPerfThrottling", PerfTab::Frame}, {"PerfScalingFramerateStart", PerfTab::Frame},
    {"PerfScalingFramerateRange", PerfTab::Frame}, {"PerfScalingMaxReduction", PerfTab::Frame},
    {"PerfScalingBias", PerfTab::Frame}, {"ResX", PerfTab::Frame}, {"ResY", PerfTab::Frame},
    {"Fullscreen", PerfTab::Frame}, {"FullscreenWindowed", PerfTab::Frame}, {"Borderless", PerfTab::Frame},
    {"UseDX11", PerfTab::Frame}, {"AllowOpenGL", PerfTab::Frame},
};

struct Range {
    const char* name;
    float lo, hi;
};

const Range kRanges[] = {
    {"DetailMode", 0, 2}, {"MaxAnisotropy", 0, 16}, {"MaxMultiSamples", 1, 8}, {"SkeletalMeshLODBias", -1, 10},
    {"StaticMeshLODBias", -1, 10}, {"ParticleLODBias", -1, 10}, {"SpeedTreeLODBias", -1, 10},
    {"ShadowFilterQualityBias", -1, 2}, {"MaterialQualityLevel", 0, 2}, {"FXAAQuality", 0, 5},
    {"MaxShadowResolution", 32, 4096}, {"MinShadowResolution", 8, 512}, {"MinPreShadowResolution", 4, 512},
    {"MaxWholeSceneDominantShadowResolution", 32, 4096}, {"ShadowFadeResolution", 8, 512},
    {"PreShadowFadeResolution", 4, 256}, {"ScreenPercentage", 25, 200}, {"MaxDrawDistanceScale", 0.1f, 3},
    {"DecalCullDistanceScale", 0, 3}, {"MaxActiveDecals", 0, 200}, {"VsyncPresentInterval", 0, 4},
    {"MotionBlurSkinning", 0, 2}, {"MaxFilterBlurSampleCount", 2, 32}, {"TexturePoolSize", 64, 4096},
    {"ShadowTexelsPerPixel", 0.25f, 8}, {"PreShadowResolutionFactor", 0.1f, 2}, {"MeshScreenPixelAreaThreshold", 0, 1024},
    {"OctreeScreenPixelAreaThreshold", 0, 2048}, {"FractureCullDistanceScale", 0, 4}, {"NumFracturedPartsScale", 0, 2},
    {"ShadowFadeExponent", 0, 2}, {"PerfScalingMaxReduction", 0, 1}, {"PerfScalingBias", 0, 1},
    {"MaxSmoothedFrameRate", 20, 1000}, {"MinSmoothedFrameRate", 0, 240}, {"MinDesiredFrameRate", 0, 240},
    {"c_FxLightsMaxActive", 0, 64}, {"c_FxLightsMaxDying", 0, 64}, {"MaxChannels", 4, 128},
    {"NearClipPlane", 1, 50}, {"OverallTextureStreamingBias", -4, 8}, {"MaxPhysicsSubsteps", 1, 10},
    {"DisplayGamma", 1, 3}, {"m_nTickGroupCount", 1, 16},
};

void apply_range(PerfItem& it, const std::string& name)
{
    for (const Range& r : kRanges)
        if (ieq(r.name, name.c_str())) {
            it.has_range = true;
            it.lo = r.lo;
            it.hi = r.hi;
            return;
        }
}

void build_sys()
{
    std::string why;
    if (!scale_ready(&why)) {
        g_b.why += "system settings: " + why + "\n";
        return;
    }
    for (const ScaleSetting& s : scale_settings()) {
        PerfItem it;
        it.src = PerfSrc::Sys;
        it.tab = PerfTab::Other;
        for (const NameTab& nt : kSysTabs)
            if (ieq(nt.name, s.name.c_str()))
                it.tab = nt.tab;
        if (it.tab == PerfTab::Other && (s.name.find("Shadow") != std::string::npos || s.name.rfind("CSM", 0) == 0))
            it.tab = PerfTab::Shadows;
        it.key = "sys:" + s.name;
        it.label = s.name;
        it.group = "SystemSettings";
        it.desc = s.desc;
        it.type = s.type;
        it.off = s.off;
        it.blocked = s.blocked;
        it.ini_section = "SystemSettings";
        it.ini_key = s.name;
        apply_range(it, s.name);
        g_b.items.push_back(std::move(it));
    }
    g_b.sys = true;
}

// ------------------------------------------------------------------ catalog: Global / Stream / Ini

struct GlobalDef {
    const char* key;
    const char* label;
    PerfTab tab;
    uint32_t type;
    uintptr_t rva;
    const char* section; // persisted under ChaosEngine.ini [section] key=label when set
    const char* desc;
};

const GlobalDef kGlobals[] = {
    {"g:ThreadedCulling", "GUseFullyMultithreadedCulling", PerfTab::Frame, kScaleBool, 0x3742F78, nullptr,
     "Fully multithreaded scene culling (the hidden THREADEDCULLING command)."},
    {"g:SpriteParticles", "SpriteParticleRendering", PerfTab::Effects, kScaleBool, 0x3746358, nullptr,
     "Sprite particle rendering (TOGGLESPRITEPARTICLES). Off hides sprite particles - including ability effects."},
    {"g:GradientAdjust", "GUseGradientAdjust", PerfTab::Rendering, kScaleBool, 0x39A9EC4, nullptr,
     "Gradient adjust pass (TOGGLEGRADIENTADJUST)."},
    {"g:DestColorFix", "bUseDestColorFix", PerfTab::Rendering, kScaleBool, 0x3743A20, "Engine.Engine",
     "Destination color fix (TOGGLEDESTCOLORFIX)."},
    {"g:TranslucentVelMask", "GTranslucentVelocityMaskThreshold", PerfTab::Rendering, kScaleFloat, 0x372FA70, nullptr,
     "Opacity above which translucency writes velocity for motion blur (SETVELOCITYMASKTHRESHOLD)."},
    {"g:AdditiveVelMask", "GAdditiveVelocityMaskThreshold", PerfTab::Rendering, kScaleFloat, 0x372FA74, nullptr,
     "Additive brightness above which velocity is written (SETVELOCITYMASKTHRESHOLD)."},
    {"g:NearClip", "NearClipPlane", PerfTab::Other, kScaleFloat, 0x370C3BC, "Engine.Engine",
     "Camera near clipping plane distance (GNearClippingPlane)."},
    {"g:SepTransFg", "ForceSeparateTranslucencyInForeground", PerfTab::Rendering, kScaleBool, 0x39A2854,
     "Engine.Engine", "Render foreground translucency in the separate translucency pass."},
    {"g:LightmapStreamingFactor", "LightmapStreamingFactor", PerfTab::Textures, kScaleFloat, 0x3720B4C,
     "TextureStreaming", "Texel density factor for lightmap streaming."},
    {"g:ShadowmapStreamingFactor", "ShadowmapStreamingFactor", PerfTab::Textures, kScaleFloat, 0x3720B50,
     "TextureStreaming", "Texel density factor for shadowmap streaming."},
    {"g:OverallTextureStreamingBias", "OverallTextureStreamingBias", PerfTab::Textures, kScaleFloat, 0x3720B54,
     "TextureStreaming", "Global mip bias for streamed textures (higher = lower resolution)."},
    {"g:NeverStreamOutTextures", "NeverStreamOutTextures", PerfTab::Textures, kScaleBool, 0x39A257C,
     "TextureStreaming", "Never evict streamed mips (uses more VRAM, avoids re-streaming hitches)."},
    {"g:MinStreamDist", "MinimumStreamingCameraToMeshDistance", PerfTab::Textures, kScaleFloat, 0x39A2580,
     "TextureStreaming", "Distance below which meshes are treated as touching the camera for streaming."},
    {"g:MinResidentMips", "MinTextureResidentMipCount", PerfTab::Textures, kScaleInt, 0x37191E4,
     "TextureStreaming", "Mips always kept resident per texture."},
    {"g:MenuLevelPoolBoost", "MenuLevelPoolBoost", PerfTab::Textures, kScaleInt, 0x3D58540, "TextureStreaming",
     "Extra streaming pool on menu levels."},
    {"g:GfxNoInvisibleAdvance", "NoInvisibleAdvance", PerfTab::Effects, kScaleBool, 0x3D56838, "Engine.Scaleform",
     "Scaleform: do not advance (run ActionScript / timelines of) UI movies that are not visible."},
};

struct StreamDef {
    const char* label;
    uint32_t type;
    uint32_t off;
    int obj; // 0 texture manager, 1 collection
    const char* desc;
};

const StreamDef kStream[] = {
    {"MemoryMargin", kScaleInt, 0x1F8, 0, "MB the streamer keeps free in the pool."},
    {"HysteresisLimit", kScaleInt, 0x1FC, 0, "MB of headroom before streaming more in again."},
    {"DropMipLevelsLimit", kScaleInt, 0x200, 0, "MB free below which mips start dropping."},
    {"StopIncreasingLimit", kScaleInt, 0x204, 0, "MB free below which no more mips stream in."},
    {"StopStreamingLimit", kScaleInt, 0x208, 0, "MB free below which streaming stops."},
    {"MinFudgeFactor", kScaleFloat, 0x20C, 0, "Lowest fudge factor (scales wanted mips down under pressure)."},
    {"FudgeFactorIncreaseRateOfChange", kScaleFloat, 0x210, 0, "How fast the fudge factor rises."},
    {"FudgeFactorDecreaseRateOfChange", kScaleFloat, 0x214, 0, "How fast the fudge factor falls."},
    {"MinRequestedMipsToConsider", kScaleInt, 0x218, 0, "Requests below this many mips are ignored."},
    {"MinTimeToGuaranteeMinMipCount", kScaleFloat, 0x21C, 0, "Seconds before min mips are guaranteed."},
    {"MaxTimeToGuaranteeMinMipCount", kScaleFloat, 0x220, 0, "Seconds after which min mips are forced."},
    {"MinEvictSize", kScaleInt, 0x224, 0, "Smallest eviction in KB."},
    {"UsePriorityStreaming", kScaleBool, 0x1B8, 0, "Prioritised streaming requests."},
    {"bAllowSwitchingStreamingSystem", kScaleBool, 0x1BC, 0, "Allow switching between streaming systems."},
    {"UseDynamicStreaming", kScaleBool, 0x1C0, 0, "Stream textures of dynamic (moving) primitives."},
    {"BoostPlayerTextures", kScaleFloat, 0x1C4, 0, "Wanted-mip boost for the player's own textures."},
    {"LoadMapTimeLimit", kScaleFloat, 0x28, 1, "Seconds spent finishing streaming during map load."},
};

struct IniDef {
    const char* section;
    const char* key;
    uint32_t type;
    PerfTab tab;
    const char* desc;
};

const IniDef kIni[] = {
    {"TextureStreaming", "PoolSize", kScaleInt, PerfTab::Startup, "Texture streaming pool in MB."},
    {"TextureStreaming", "MinimumPoolSize", kScaleInt, PerfTab::Startup, "Smallest pool the auto size may pick."},
    {"TextureStreaming", "MaximumPoolSize", kScaleInt, PerfTab::Startup, "Largest pool the auto size may pick."},
    {"TextureStreaming", "TemporalAAMemoryReserve", kScaleFloat, PerfTab::Startup, "MB reserved for temporal AA."},
    {"Engine.Engine", "bUseTextureStreaming", kScaleBool, PerfTab::Startup, "Texture streaming at all."},
    {"Engine.Engine", "bKeepAllMaterialQualityLevelsLoaded", kScaleBool, PerfTab::Startup,
     "Keep shaders of every material quality loaded (more memory, instant quality switches)."},
    {"Engine.Engine", "bDisablePhysXHardwareSupport", kScaleBool, PerfTab::Startup, "Never use GPU PhysX."},
    {"Engine.Engine", "PhysXGpuHeapSize", kScaleInt, PerfTab::Startup, "GPU PhysX heap in MB."},
    {"Engine.Engine", "PhysXMeshCacheSize", kScaleInt, PerfTab::Startup, "GPU PhysX mesh cache in MB."},
    {"Engine.ISVHacks", "bInitializeShadersOnDemand", kScaleBool, PerfTab::Startup,
     "Compile/initialise shaders when first used instead of at load (faster load, first-use hitches)."},
    {"Engine.ISVHacks", "DisableATITextureFilterOptimizationChecks", kScaleBool, PerfTab::Startup,
     "AMD texture filter optimisation checks."},
    {"Engine.ISVHacks", "UseMinimalNVIDIADriverShaderOptimization", kScaleBool, PerfTab::Startup,
     "Ask the NVIDIA driver for minimal shader optimisation (faster compiles, slower shaders)."},
    {"Rendering.General", "ScratchVertexBufferMb", kScaleFloat, PerfTab::Startup, "Dynamic vertex scratch buffer MB."},
    {"Rendering.General", "ScratchIndexBufferMb", kScaleFloat, PerfTab::Startup, "Dynamic index scratch buffer MB."},
    {"MemoryPools", "FLightPrimitiveInteractionInitialBlockSize", kScaleInt, PerfTab::Startup,
     "Initial light/primitive interaction pool block."},
    {"Core.System", "MaxObjectsNotConsideredByGC", kScaleInt, PerfTab::Startup,
     "Objects at the start of GObjects the garbage collector skips."},
    {"PComDynamicResolutionScaler", "bRequireCameraMotion", kScaleBool, PerfTab::Startup,
     "Dynamic resolution only scales while the camera moves."},
};

bool build_matches()
{
    auto* base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    IMAGE_DOS_HEADER dos;
    if (!rd(base, &dos, sizeof dos))
        return false;
    IMAGE_NT_HEADERS64 nt;
    if (!rd(base + dos.e_lfanew, &nt, sizeof nt))
        return false;
    return nt.FileHeader.TimeDateStamp == kBuildStamp && nt.OptionalHeader.SizeOfImage == kBuildImageSize;
}

void build_static()
{
    g_b.base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    g_b.build_ok = build_matches();
    if (!g_b.build_ok) {
        g_b.why += "engine globals / streaming / startup ini: Paladins.exe is not build 0x679BFE80 (patched?)\n";
        return;
    }
    for (const GlobalDef& d : kGlobals) {
        PerfItem it;
        it.src = PerfSrc::Global;
        it.tab = d.tab;
        it.key = d.key;
        it.label = d.label;
        it.group = d.section && ieq(d.section, "TextureStreaming") ? "TextureStreaming (live)"
                   : d.section && ieq(d.section, "Engine.Scaleform")  ? "Scaleform UI"
                                                                      : "Engine globals";
        it.desc = d.desc;
        it.type = d.type;
        it.rva = d.rva;
        if (d.section) {
            it.ini_section = d.section;
            it.ini_key = d.label;
        }
        apply_range(it, d.label);
        g_b.items.push_back(std::move(it));
    }
    for (const StreamDef& d : kStream) {
        PerfItem it;
        it.src = PerfSrc::Stream;
        it.tab = PerfTab::Textures;
        it.key = std::string("stream:") + d.label;
        it.label = d.label;
        it.group = "TextureStreaming (live)";
        it.desc = d.desc;
        it.type = d.type;
        it.off = d.off;
        it.stream_obj = d.obj;
        it.ini_section = "TextureStreaming";
        it.ini_key = d.label;
        g_b.items.push_back(std::move(it));
    }
    g_b.ini_ok = code_is(kGetBool, kGetBoolPro, sizeof kGetBoolPro) && code_is(kGetInt, kGetIntPro, sizeof kGetIntPro) &&
                 code_is(kGetFloat, kGetIntPro, sizeof kGetIntPro) && code_is(kSetBool, kSetBoolPro, sizeof kSetBoolPro) &&
                 code_is(kSetInt, kSetIntPro, sizeof kSetIntPro) && code_is(kSetFloat, kSetFloatPro, sizeof kSetFloatPro) &&
                 code_is(kFlush, kFlushPro, sizeof kFlushPro) && code_is(kAppFree, kFreePro, sizeof kFreePro);
    if (!g_b.ini_ok) {
        g_b.why += "startup ini: config functions do not match\n";
        return;
    }
    for (const IniDef& d : kIni) {
        PerfItem it;
        it.src = PerfSrc::Ini;
        it.tab = d.tab;
        it.key = std::string("ini:") + d.section + "." + d.key;
        it.label = d.key;
        it.group = std::string("ChaosEngine.ini [") + d.section + "]";
        it.desc = d.desc;
        it.type = d.type;
        it.ini_section = d.section;
        it.ini_key = d.key;
        it.startup = true;
        g_b.items.push_back(std::move(it));
    }
}

// ------------------------------------------------------------------ catalog: Prop

std::string leaf(void* obj)
{
    char buf[128] = {};
    if (!obj || !g_api->leaf_name(obj, buf, sizeof buf))
        return "";
    return buf;
}

// Tabs for Engine.Engine / Client / viewport properties that are about frame pacing.
PerfTab prop_tab(const PropClass& c, const std::string& name)
{
    static const char* const frame[] = {"bSmoothFrameRate",   "MaxSmoothedFrameRate", "MinSmoothedFrameRate",
                                        "MinDesiredFrameRate", "MaxDeltaTime",         "bUseDynamicResolutionScaler",
                                        "bPauseOnLossOfFocus"};
    for (const char* f : frame)
        if (ieq(f, name.c_str()))
            return PerfTab::Frame;
    return c.tab;
}

void build_props()
{
    if (!g_api->engine())
        return; // asked again later
    int added = 0;
    for (int ci = 0; ci < kClassCount; ++ci) {
        PropClass& c = g_classes[ci];
        c.cls = g_api->find_class(c.path);
        if (!c.cls)
            continue;
        std::vector<std::string> seen;
        for (void* s = c.cls; s; s = rdp(static_cast<uint8_t*>(s) + kUStructSuper)) {
            const std::string sname = leaf(s);
            if (sname == "Object")
                break;
            int guard = 0;
            for (void* p = rdp(static_cast<uint8_t*>(s) + kUStructChildren); p && guard < 4096;
                 p = rdp(static_cast<uint8_t*>(p) + kUFieldNext), ++guard) {
                const std::string kind = leaf(g_api->class_of(p));
                uint32_t type;
                if (kind == "BoolProperty")
                    type = kScaleBool;
                else if (kind == "IntProperty" || kind == "ByteProperty")
                    type = kScaleInt;
                else if (kind == "FloatProperty")
                    type = kScaleFloat;
                else
                    continue;
                uint64_t flags = 0;
                if (!rd(static_cast<uint8_t*>(p) + kUPropFlags, &flags, sizeof flags) ||
                    !(flags & (kCpfConfig | kCpfGlobalConfig)))
                    continue;
                const std::string name = leaf(p);
                if (name.empty() || std::find(seen.begin(), seen.end(), name) != seen.end())
                    continue;
                if (c.allow) {
                    bool ok = false;
                    for (const char* const* a = c.allow; *a; ++a)
                        ok |= ieq(*a, name.c_str());
                    if (!ok)
                        continue;
                }
                TempestField f;
                if (!g_api->field(c.cls, name.c_str(), &f))
                    continue;
                seen.push_back(name);
                PerfItem it;
                it.src = PerfSrc::Prop;
                it.tab = prop_tab(c, name);
                it.key = std::string("prop:") + c.path + "." + name;
                it.label = name;
                it.group = std::string(c.path) + (sname != leaf(c.cls) ? "  (" + sname + ")" : "");
                it.desc = std::string(c.path) + " config property (" + sname + "), applied to every live instance "
                          "and the class defaults.";
                it.type = type;
                it.off = f.offset;
                it.mask = type == kScaleBool ? f.bit_mask : 0;
                it.width = kind == "ByteProperty" ? 1 : 4;
                it.prop_class = ci;
                it.ini_section = sname;
                it.ini_key = name;
                if (type == kScaleBool && !it.mask)
                    continue;
                apply_range(it, name);
                g_b.items.push_back(std::move(it));
                ++added;
            }
        }
    }
    g_b.props = true;
    logf("perf: %d config properties from %d classes", added, kClassCount);
}

// ------------------------------------------------------------------ objects

void* field_obj(void* obj, const char* name)
{
    if (!obj)
        return nullptr;
    TempestField f;
    if (!g_api->field(obj, name, &f))
        return nullptr;
    return rdp(static_cast<uint8_t*>(obj) + f.offset);
}

void* locate(Loc loc)
{
    void* engine = g_api->engine();
    void* pc = g_api->local_player();
    switch (loc) {
    case Loc::Engine:
        return engine;
    case Loc::Client:
        return field_obj(engine, "Client");
    case Loc::Viewport:
        return field_obj(engine, "GameViewport");
    case Loc::Pc:
        return pc;
    case Loc::World:
        return field_obj(pc, "WorldInfo");
    case Loc::LocalPlayer:
        return field_obj(pc, "Player");
    case Loc::Scan:
        break;
    }
    return nullptr;
}

bool is_default(void* obj)
{
    return leaf(obj).rfind("Default__", 0) == 0;
}

void scan_objects()
{
    for (PropClass& c : g_classes) {
        c.objs.clear();
        c.live = 0;
    }
    const size_t n = g_api->object_count();
    std::vector<void*> defaults[kClassCount];
    for (size_t i = 0; i < n; ++i) {
        void* o = g_api->object_at(i);
        if (!o)
            continue;
        for (int ci = 0; ci < kClassCount; ++ci) {
            PropClass& c = g_classes[ci];
            if (!c.cls || !g_api->is_a(o, c.cls))
                continue;
            if (is_default(o))
                defaults[ci].push_back(o);
            else if (c.loc == Loc::Scan)
                c.objs.push_back(o);
        }
    }
    for (int ci = 0; ci < kClassCount; ++ci) {
        PropClass& c = g_classes[ci];
        if (c.loc != Loc::Scan) {
            void* o = locate(c.loc);
            if (o && c.cls && g_api->is_a(o, c.cls))
                c.objs.push_back(o);
        }
        c.live = static_cast<int>(c.objs.size());
        c.objs.insert(c.objs.end(), defaults[ci].begin(), defaults[ci].end());
    }
    g_b.scanned_at = GetTickCount64();
}

void* g_world = nullptr;

// A new map means new WorldInfo / managers / audio objects: scan once per world.
void rescan_on_map_change()
{
    void* w = locate(Loc::World);
    if (w != g_world) {
        g_world = w;
        scan_objects();
    }
}

// First live instance, else a class default. A full scan only when asked to
// (writes), never from the per-frame reads.
void* first_obj(PropClass& c, bool allow_scan = false)
{
    rescan_on_map_change();
    for (int pass = 0; pass < 2; ++pass) {
        if (c.loc != Loc::Scan) {
            void* o = locate(c.loc);
            if (o && c.cls && g_api->is_a(o, c.cls))
                return o;
        }
        for (void* o : c.objs)
            if (g_api->is_a(o, c.cls))
                return o;
        if (pass == 0 && allow_scan && GetTickCount64() - g_b.scanned_at > 3000)
            scan_objects();
        else
            break;
    }
    return nullptr;
}

// ------------------------------------------------------------------ stream objects

void* stream_obj(int which)
{
    void* coll = rdp(g_b.base + kGStreamingManager);
    if (!coll || which == 1)
        return coll;
    void* data = rdp(static_cast<uint8_t*>(coll) + 0x10);
    int32_t count = 0;
    if (!data || !rd(static_cast<uint8_t*>(coll) + 0x18, &count, 4) || count < 0 || count > 16)
        return nullptr;
    for (int i = 0; i < count; ++i) {
        void* m = rdp(static_cast<uint8_t*>(data) + 8 * i);
        if (m && rdp(m) == g_b.base + kTexStreamerVtbl)
            return m;
    }
    return nullptr;
}

// ------------------------------------------------------------------ value io

bool read_prop(void* obj, const PerfItem& it, uint32_t* bits)
{
    uint8_t* at = static_cast<uint8_t*>(obj) + it.off;
    if (it.type == kScaleBool) {
        uint32_t v = 0;
        if (!rd(at, &v, 4))
            return false;
        *bits = (v & it.mask) ? 1u : 0u;
        return true;
    }
    if (it.width == 1) {
        uint8_t b = 0;
        if (!rd(at, &b, 1))
            return false;
        *bits = b;
        return true;
    }
    return rd(at, bits, 4) != 0;
}

bool write_prop(void* obj, const PerfItem& it, uint32_t bits)
{
    uint8_t* at = static_cast<uint8_t*>(obj) + it.off;
    if (it.type == kScaleBool) {
        uint32_t v = 0;
        if (!rd(at, &v, 4))
            return false;
        v = bits ? (v | it.mask) : (v & ~it.mask);
        return wr(at, &v, 4) != 0;
    }
    if (it.width == 1) {
        int32_t i;
        std::memcpy(&i, &bits, 4);
        const uint8_t b = static_cast<uint8_t>(std::max(0, std::min(255, i)));
        return wr(at, &b, 1) != 0;
    }
    return wr(at, &bits, 4) != 0;
}

std::string save_config(PropClass& c)
{
    void* obj = first_obj(c, true);
    if (!obj)
        return "";
    void* fn = g_api->find_function(obj, "SaveConfig");
    alignas(16) uint8_t params[64] = {};
    if (!fn || !guarded_call(obj, fn, params))
        return std::string(c.path) + ".SaveConfig failed; ";
    return "";
}

std::string fstring_to_utf8(const uint8_t* fs)
{
    const wchar_t* data = nullptr;
    int32_t count = 0;
    std::memcpy(&data, fs, 8);
    std::memcpy(&count, fs + 8, 4);
    std::string out;
    if (!data || count <= 0 || count > 4096)
        return out;
    std::vector<wchar_t> w(static_cast<size_t>(count));
    if (!rd(data, w.data(), w.size() * sizeof(wchar_t)))
        return out;
    for (wchar_t c : w) {
        if (!c)
            break;
        out += c < 0x80 ? static_cast<char>(c) : '?';
    }
    return out;
}

int free_raw(void* p)
{
    __try {
        reinterpret_cast<FreeFn>(g_b.base + kAppFree)(p);
        return 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

} // namespace

// ================================================================== public

const char* perf_tab_name(PerfTab t)
{
    switch (t) {
    case PerfTab::Rendering: return "Rendering";
    case PerfTab::Shadows: return "Shadows";
    case PerfTab::Detail: return "Detail & LOD";
    case PerfTab::Textures: return "Textures";
    case PerfTab::Frame: return "Frame & Display";
    case PerfTab::Engine: return "Engine";
    case PerfTab::Effects: return "Effects & Audio";
    case PerfTab::Startup: return "Startup (ini)";
    case PerfTab::Other: return "Other";
    case PerfTab::Count: break;
    }
    return "?";
}

bool perf_backend_init(std::string* why)
{
    if (g_b.items.empty() && !g_b.sys && !g_b.build_ok && !g_b.base) {
        build_sys();
        build_static();
    }
    if (!g_b.props && g_api->engine()) {
        build_props();
        scan_objects();
    }
    if (why)
        *why = g_b.why;
    return !g_b.items.empty();
}

const std::vector<PerfItem>& perf_items()
{
    return g_b.items;
}

int perf_find(const std::string& key)
{
    for (size_t i = 0; i < g_b.items.size(); ++i)
        if (_stricmp(g_b.items[i].key.c_str(), key.c_str()) == 0)
            return static_cast<int>(i);
    return -1;
}

bool perf_read(const PerfItem& it, uint32_t* bits)
{
    switch (it.src) {
    case PerfSrc::Sys: {
        static uint8_t snap[kScaleDataBytes];
        static ULONGLONG at = 0;
        // one snapshot per ~frame for 131 reads
        const ULONGLONG now = GetTickCount64();
        if (now != at) {
            if (!scale_snapshot(snap))
                return false;
            at = now;
        }
        std::memcpy(bits, snap + it.off, 4);
        return true;
    }
    case PerfSrc::Global:
        return rd(g_b.base + it.rva, bits, 4) != 0;
    case PerfSrc::Stream: {
        void* o = stream_obj(it.stream_obj);
        return o && rd(static_cast<uint8_t*>(o) + it.off, bits, 4) != 0;
    }
    case PerfSrc::Prop: {
        void* o = first_obj(g_classes[it.prop_class]);
        return o && read_prop(o, it, bits);
    }
    case PerfSrc::Ini: {
        const std::wstring s = widen(it.ini_section), k = widen(it.ini_key);
        uint32_t v = 0;
        if (!ini_get_raw(it.type, s.c_str(), k.c_str(), &v))
            return false;
        *bits = v;
        return true;
    }
    }
    return false;
}

std::string perf_write(const std::vector<PerfEdit>& edits, const std::vector<std::pair<uint32_t, uint32_t>>& tex_changes)
{
    std::string err;
    std::vector<ScaleChange> sys;
    for (const auto& t : tex_changes)
        sys.push_back({t.first, t.second});
    bool ini_dirty = false;
    for (const PerfEdit& e : edits) {
        if (e.item < 0 || e.item >= static_cast<int>(g_b.items.size()))
            continue;
        const PerfItem& it = g_b.items[static_cast<size_t>(e.item)];
        if (it.blocked)
            continue;
        switch (it.src) {
        case PerfSrc::Sys:
            sys.push_back({it.off, e.bits});
            break;
        case PerfSrc::Global:
            if (!wr(g_b.base + it.rva, &e.bits, 4))
                err += it.label + " write failed; ";
            break;
        case PerfSrc::Stream: {
            void* o = stream_obj(it.stream_obj);
            if (!o || !wr(static_cast<uint8_t*>(o) + it.off, &e.bits, 4))
                err += it.label + ": no texture streamer; ";
            break;
        }
        case PerfSrc::Prop: {
            PropClass& c = g_classes[it.prop_class];
            first_obj(c, true); // re-scan if stale
            int n = 0;
            for (void* o : c.objs)
                if (g_api->is_a(o, c.cls) && write_prop(o, it, e.bits))
                    ++n;
            if (!n)
                err += it.label + ": no " + c.path + " object; ";
            break;
        }
        case PerfSrc::Ini: {
            const std::wstring s = widen(it.ini_section), k = widen(it.ini_key);
            if (!ini_set_raw(it.type, s.c_str(), k.c_str(), e.bits))
                err += it.label + " ini write failed; ";
            ini_dirty = true;
            break;
        }
        }
    }
    if (!sys.empty()) {
        const std::string e2 = scale_apply(sys.data(), static_cast<int>(sys.size()), false);
        if (!e2.empty())
            err += e2 + "; ";
    }
    if (ini_dirty && !ini_flush_raw())
        err += "ini flush failed; ";
    return err;
}

std::string perf_save_all()
{
    std::string err = scale_save();
    if (!err.empty())
        err += "; ";
    for (PropClass& c : g_classes)
        if (c.cls)
            err += save_config(c);
    if (g_b.ini_ok) {
        for (const PerfItem& it : g_b.items) {
            if ((it.src != PerfSrc::Global && it.src != PerfSrc::Stream) || it.ini_key.empty())
                continue;
            uint32_t bits = 0;
            if (!perf_read(it, &bits))
                continue;
            const std::wstring s = widen(it.ini_section), k = widen(it.ini_key);
            if (!ini_set_raw(it.type, s.c_str(), k.c_str(), bits))
                err += it.label + " ini write failed; ";
        }
        if (!ini_flush_raw())
            err += "ini flush failed; ";
    }
    logf("perf: saved to the game's ini files%s%s", err.empty() ? "" : ": ", err.c_str());
    return err;
}

std::string perf_exec(const char* cmd)
{
    void* pc = g_api->local_player();
    if (!pc)
        return "no player controller";
    void* fn = g_api->find_function(pc, "ConsoleCommand");
    TempestField fc, fr;
    if (!fn || !g_api->field(fn, "Command", &fc) || !g_api->field(fn, "ReturnValue", &fr))
        return "ConsoleCommand not found";
    std::wstring w = widen(cmd ? cmd : "");
    alignas(16) uint8_t params[256] = {};
    const wchar_t* data = w.c_str();
    const int32_t count = static_cast<int32_t>(w.size() + 1);
    if (fc.offset + 16 > sizeof params || fr.offset + 16 > sizeof params)
        return "ConsoleCommand layout unexpected";
    std::memcpy(params + fc.offset, &data, 8);
    std::memcpy(params + fc.offset + 8, &count, 4);
    std::memcpy(params + fc.offset + 12, &count, 4);
    if (!guarded_call(pc, fn, params))
        return "ConsoleCommand failed";
    const std::string reply = fstring_to_utf8(params + fr.offset);
    void* rdata = nullptr;
    std::memcpy(&rdata, params + fr.offset, 8);
    if (rdata && g_b.build_ok)
        free_raw(rdata);
    logf("perf: exec %s -> %s", cmd ? cmd : "", reply.c_str());
    return reply.empty() ? std::string("ok") : reply;
}

void perf_refresh_objects()
{
    if (g_b.props)
        scan_objects();
}

std::string perf_objects_summary()
{
    std::string out;
    for (PropClass& c : g_classes) {
        if (!c.cls)
            continue;
        char b[160];
        std::snprintf(b, sizeof b, "%s: %d live, %d defaults\n", c.path, c.live, static_cast<int>(c.objs.size()) - c.live);
        out += b;
    }
    return out;
}

// ------------------------------------------------------------------ text

std::string perf_format(const PerfItem& it, uint32_t bits)
{
    char b[48];
    if (it.type == kScaleBool)
        return bits ? "true" : "false";
    if (it.type == kScaleInt) {
        int32_t i;
        std::memcpy(&i, &bits, 4);
        std::snprintf(b, sizeof b, "%d", i);
        return b;
    }
    float f;
    std::memcpy(&f, &bits, 4);
    std::snprintf(b, sizeof b, "%g", f);
    return b;
}

bool perf_parse(const PerfItem& it, const std::string& text, uint32_t* bits)
{
    std::string v;
    for (char c : text)
        if (!std::isspace(static_cast<unsigned char>(c)) && c != ';')
            v += c;
    if (v.empty())
        return false;
    char* end = nullptr;
    if (it.type == kScaleBool) {
        if (ieq(v.c_str(), "true") || ieq(v.c_str(), "on") || ieq(v.c_str(), "yes") || v == "1")
            *bits = 1;
        else if (ieq(v.c_str(), "false") || ieq(v.c_str(), "off") || ieq(v.c_str(), "no") || v == "0")
            *bits = 0;
        else
            return false;
        return true;
    }
    if (it.type == kScaleInt) {
        const long n = std::strtol(v.c_str(), &end, 0);
        if (*end)
            return false;
        const int32_t i = static_cast<int32_t>(n);
        std::memcpy(bits, &i, 4);
        return true;
    }
    if (v.back() == 'f' || v.back() == 'F')
        v.pop_back();
    const float f = std::strtof(v.c_str(), &end);
    if (*end)
        return false;
    std::memcpy(bits, &f, 4);
    return true;
}

// ------------------------------------------------------------------ profiles

std::string perf_profile_dir()
{
    const char* d = g_api->mod_dir(g_mod);
    return std::string(d ? d : ".") + "\\perf";
}

std::vector<std::string> perf_profiles()
{
    std::vector<std::string> out;
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA((perf_profile_dir() + "\\*.ini").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE)
        return out;
    do {
        std::string n = fd.cFileName;
        if (n.size() > 4)
            out.push_back(n.substr(0, n.size() - 4));
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    std::sort(out.begin(), out.end());
    return out;
}

namespace {

std::string trim(const std::string& s)
{
    size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a])))
        ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1])))
        --b;
    return s.substr(a, b - a);
}

bool valid_name(const std::string& n)
{
    if (n.empty() || n.size() > 64)
        return false;
    for (char c : n)
        if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-' || c == ' '))
            return false;
    return true;
}

// "(MinLODSize=2,MaxLODSize=2,MaxLODSizeTexturePack=2,LODBias=3,...)" -> "min,max,pack,bias" sizes.
std::string ue3_texgroup(const std::string& v)
{
    long mn = -1, mx = -1, pk = -1, bias = 0x7fffffff;
    std::string body = v;
    body.erase(std::remove(body.begin(), body.end(), '('), body.end());
    body.erase(std::remove(body.begin(), body.end(), ')'), body.end());
    size_t pos = 0;
    while (pos < body.size()) {
        size_t comma = body.find(',', pos);
        if (comma == std::string::npos)
            comma = body.size();
        const std::string kv = body.substr(pos, comma - pos);
        const size_t eq = kv.find('=');
        if (eq != std::string::npos) {
            const std::string k = trim(kv.substr(0, eq));
            const long n = std::strtol(trim(kv.substr(eq + 1)).c_str(), nullptr, 10);
            if (ieq(k.c_str(), "MinLODSize"))
                mn = n;
            else if (ieq(k.c_str(), "MaxLODSize"))
                mx = n;
            else if (ieq(k.c_str(), "MaxLODSizeTexturePack"))
                pk = n;
            else if (ieq(k.c_str(), "LODBias"))
                bias = n;
        }
        pos = comma + 1;
    }
    if (mx < 1)
        return "";
    if (pk < 1)
        pk = mx;
    if (mn < 1)
        mn = 1;
    char b[96];
    std::snprintf(b, sizeof b, "%ld,%ld,%ld,%s", mn, mx, pk,
                  bias == 0x7fffffff ? "keep" : std::to_string(bias).c_str());
    return b;
}

} // namespace

std::string perf_profile_write(const std::string& name, const PerfProfileData& d)
{
    if (!valid_name(name))
        return "profile names: letters, digits, space, _ and - (max 64)";
    CreateDirectoryA(perf_profile_dir().c_str(), nullptr);
    const std::string path = perf_profile_dir() + "\\" + name + ".ini";
    FILE* f = nullptr;
    if (fopen_s(&f, path.c_str(), "wb") != 0 || !f)
        return "cannot write " + path;
    std::fprintf(f, "; Paladins performance profile (perftweaks Performance panel, F7)\r\n[Profile]\r\n");
    for (const auto& kv : d.values)
        std::fprintf(f, "%s=%s\r\n", kv.first.c_str(), kv.second.c_str());
    std::fclose(f);
    logf("perf: profile saved %s (%d values)", path.c_str(), static_cast<int>(d.values.size()));
    return "";
}

bool perf_profile_read(const std::string& path_or_name, PerfProfileData* d, std::string* err)
{
    std::string path = path_or_name;
    if (path.find('\\') == std::string::npos && path.find('/') == std::string::npos)
        path = perf_profile_dir() + "\\" + path + (path.size() > 4 && ieq(path.c_str() + path.size() - 4, ".ini") ? "" : ".ini");
    FILE* f = nullptr;
    if (fopen_s(&f, path.c_str(), "rb") != 0 || !f) {
        *err = "cannot open " + path;
        return false;
    }
    std::string section, line;
    auto flush = [&] {
        std::string l = trim(line);
        line.clear();
        if (l.empty() || l[0] == ';' || l[0] == '#')
            return;
        if (l.front() == '[' && l.back() == ']') {
            section = l.substr(1, l.size() - 2);
            return;
        }
        const size_t eq = l.find('=');
        if (eq == std::string::npos)
            return;
        const std::string k = trim(l.substr(0, eq)), v = trim(l.substr(eq + 1));
        if (ieq(section.c_str(), "Profile")) {
            d->values.push_back({k, v});
            return;
        }
        // A UE3 ini: [SystemSettings] and any section our items persist under.
        if (ieq(section.c_str(), "SystemSettings") && _strnicmp(k.c_str(), "TEXTUREGROUP_", 13) == 0) {
            const std::string t = ue3_texgroup(v);
            if (!t.empty())
                d->values.push_back({"tex:" + k.substr(13), t});
            return;
        }
        if (ieq(section.c_str(), "SystemSettings")) {
            d->values.push_back({"sys:" + k, v});
            return;
        }
        for (const PerfItem& it : g_b.items)
            if (ieq(it.ini_section.c_str(), section.c_str()) && ieq(it.ini_key.c_str(), k.c_str())) {
                d->values.push_back({it.key, v});
                return;
            }
    };
    int c;
    while ((c = std::fgetc(f)) != EOF) {
        if (c == '\n')
            flush();
        else if (c != '\r')
            line += static_cast<char>(c);
    }
    flush();
    std::fclose(f);
    return true;
}

bool perf_profile_delete(const std::string& name)
{
    if (!valid_name(name))
        return false;
    if (perf_autoload_name() == name)
        perf_set_autoload("");
    return DeleteFileA((perf_profile_dir() + "\\" + name + ".ini").c_str()) != 0;
}

std::string perf_autoload_name()
{
    FILE* f = nullptr;
    if (fopen_s(&f, (perf_profile_dir() + "\\autoload.txt").c_str(), "rb") != 0 || !f)
        return "";
    char b[80] = {};
    const size_t n = std::fread(b, 1, sizeof b - 1, f);
    std::fclose(f);
    return trim(std::string(b, n));
}

void perf_set_autoload(const std::string& name)
{
    const std::string path = perf_profile_dir() + "\\autoload.txt";
    if (name.empty()) {
        DeleteFileA(path.c_str());
        return;
    }
    CreateDirectoryA(perf_profile_dir().c_str(), nullptr);
    FILE* f = nullptr;
    if (fopen_s(&f, path.c_str(), "wb") == 0 && f) {
        std::fputs(name.c_str(), f);
        std::fclose(f);
    }
}
