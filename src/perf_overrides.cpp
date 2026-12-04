// Content overrides (see perf_overrides.h).
//
// The sweep walks GObjects a slice per pump (class -> override mask cached, so an object
// costs one class read and a hash lookup), writes the wanted value into every object of
// an enabled override's class (subclasses included, class defaults included so later
// spawns start from it), remembers each object's own value, and re-attaches components
// whose flag is only read when the render proxy is built (ActorComponent.ForceUpdate).
// Disabling an override puts every remembered value back. Objects that die are dropped
// at the end of each full pass.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include "perf_overrides.h"

#include "api.h"
#include "scale.h"

#include <windows.h>

#include <cstdio>
#include <cstring>
#include <deque>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

constexpr size_t kUObjectClass = 0x50;
constexpr size_t kUStructSuper = 0x78;
constexpr int kSlice = 3000;    // objects per pump
constexpr int kReattachPerPump = 24;

struct Def {
    const char* cls;
    const char* prop;
    const char* group;
    uint32_t type;
    bool reattach;
    float lo, hi; // lo == hi: no slider
    const char* desc;
};

constexpr uint32_t B = kScaleBool, I = kScaleInt, F = kScaleFloat;

const Def kDefs[] = {
    // characters and skeletal meshes
    {"Engine.SkeletalMeshComponent", "bUpdateSkelWhenNotRendered", "Skeletal meshes", B, false, 0, 0,
     "Update the skeleton of meshes that are not on screen. Off saves animation CPU."},
    {"Engine.SkeletalMeshComponent", "bTickAnimNodesWhenNotRendered", "Skeletal meshes", B, false, 0, 0,
     "Tick animation trees of meshes that are not on screen."},
    {"Engine.SkeletalMeshComponent", "bIgnoreControllersWhenNotRendered", "Skeletal meshes", B, false, 0, 0,
     "Skip skeletal controllers (IK, look-at) on meshes that are not on screen."},
    {"Engine.SkeletalMeshComponent", "bSkipAllUpdateWhenPhysicsAsleep", "Skeletal meshes", B, false, 0, 0,
     "Skip every update of ragdolls whose physics sleeps."},
    {"Engine.SkeletalMeshComponent", "bUseTickOptimization", "Skeletal meshes", B, false, 0, 0,
     "Engine tick optimisation for skeletal meshes."},
    {"Engine.SkeletalMeshComponent", "ForcedLodModel", "Skeletal meshes", I, false, 0, 6,
     "Force a mesh LOD: 0 = automatic, N = LOD N-1 (higher = fewer polygons)."},
    {"Engine.SkeletalMeshComponent", "MinLodModel", "Skeletal meshes", I, false, 0, 5,
     "Never use a LOD better than this (0 = full detail)."},
    {"Engine.SkeletalMeshComponent", "AnimationLODFrameRate", "Skeletal meshes", I, false, 0, 60,
     "Animation update rate for distant meshes (AnimationLODDistanceFactor)."},
    {"Engine.SkeletalMeshComponent", "AnimationLODDistanceFactor", "Skeletal meshes", F, false, 0, 1,
     "Screen-size factor below which animation updates at AnimationLODFrameRate."},
    {"Engine.SkeletalMeshComponent", "bPerBoneMotionBlur", "Skeletal meshes", B, true, 0, 0,
     "Per-bone motion blur velocities (needs the previous frame's bones)."},
    {"Engine.SkeletalMeshComponent", "bUpdateMorphWhenParentAnimComponentExists", "Skeletal meshes", B, false, 0, 0,
     "Update morph targets of attached meshes."},
    {"Engine.SkeletalMeshComponent", "bEnableClothSimulation", "Skeletal meshes", B, false, 0, 0,
     "Cloth simulation (capes, banners)."},
    {"Engine.SkeletalMeshComponent", "bAutoFreezeClothWhenNotRendered", "Skeletal meshes", B, false, 0, 0,
     "Freeze cloth while off screen."},
    {"Engine.SkeletalMeshComponent", "bAutoFreezeApexClothingWhenNotRendered", "Skeletal meshes", B, false, 0, 0,
     "Freeze APEX clothing while off screen."},
    {"TgGame.TgPawn", "c_bUpdateSkelMeshWhenNotRendered", "Skeletal meshes", B, false, 0, 0,
     "Paladins' own switch: update champion skeletons while off screen."},
    {"TgGame.TgPawn", "c_bApplyDropShadow", "Skeletal meshes", B, false, 0, 0, "Champion drop shadow (blob under feet)."},
    {"TgGame.TgPawn", "m_bApplyDistanceFade", "Skeletal meshes", B, false, 0, 0, "Distance fade of champions."},
    // every primitive (meshes, particles, decals ...)
    {"Engine.PrimitiveComponent", "bCastDynamicShadow", "All primitives", B, true, 0, 0,
     "Cast dynamic shadows. Off removes every dynamic shadow caster (characters included)."},
    {"Engine.PrimitiveComponent", "CastShadow", "All primitives", B, true, 0, 0, "Cast any shadow."},
    {"Engine.PrimitiveComponent", "bAcceptsDynamicLights", "All primitives", B, true, 0, 0,
     "Lit by dynamic lights (ability lights, muzzle flashes)."},
    {"Engine.PrimitiveComponent", "bAllowAmbientOcclusion", "All primitives", B, true, 0, 0, "Receive ambient occlusion."},
    {"Engine.PrimitiveComponent", "bAcceptsDynamicDecals", "All primitives", B, true, 0, 0,
     "Receive dynamic decals (impacts, scorch marks)."},
    {"Engine.PrimitiveComponent", "bUseAsOccluder", "All primitives", B, true, 0, 0,
     "Used as an occluder in occlusion culling."},
    {"Engine.PrimitiveComponent", "bAllowApproximateOcclusion", "All primitives", B, true, 0, 0,
     "Allow approximate (cheaper, one-frame-late) occlusion."},
    {"Engine.PrimitiveComponent", "bUseOnePassLightingOnTranslucency", "All primitives", B, true, 0, 0,
     "Single-pass lighting for translucency."},
    {"Engine.StaticMeshComponent", "ForcedLodModel", "Static meshes", I, true, 0, 6,
     "Force a static mesh LOD: 0 = automatic, N = LOD N-1."},
    // particles
    {"Engine.ParticleSystemComponent", "bSkipUpdateDynamicDataDuringTick", "Particles", B, false, 0, 0,
     "Do not send render data every tick."},
    {"Engine.ParticleSystemComponent", "bSkipBoundsUpdate", "Particles", B, false, 0, 0, "Skip per-tick bounds updates."},
    {"Engine.ParticleSystemComponent", "MaxTimeBeforeForceUpdateTransform", "Particles", F, false, 0, 5,
     "Seconds between forced transform updates."},
    {"Engine.ParticleSystemComponent", "SecondsBeforeInactive", "Particles", F, false, 0, 10,
     "Seconds off screen before an emitter stops ticking (0 = never)."},
    {"Engine.ParticleSystem", "SystemUpdateMode", "Particle assets", I, false, 0, 1,
     "0 = real time, 1 = fixed time step (UpdateTime_FPS)."},
    {"Engine.ParticleSystem", "UpdateTime_FPS", "Particle assets", F, false, 10, 120,
     "Simulation rate when SystemUpdateMode is fixed."},
    {"Engine.ParticleSystem", "LODDistanceCheckTime", "Particle assets", F, false, 0, 5,
     "Seconds between particle LOD distance checks."},
    {"Engine.ParticleSystem", "LODMethod", "Particle assets", I, false, 0, 2,
     "0 = automatic by distance, 1 = direct set, 2 = activate automatic."},
    {"Engine.WorldInfo", "m_fPerfParticleScale", "Particles", F, false, 0, 1,
     "Paladins' particle spawn scale for performance."},
    // lighting
    {"Engine.DynamicLightEnvironmentComponent", "InvisibleUpdateTime", "Light environments", F, false, 0, 30,
     "Seconds between lighting updates of objects that are not visible."},
    {"Engine.DynamicLightEnvironmentComponent", "MinTimeBetweenFullUpdates", "Light environments", F, false, 0, 5,
     "Minimum seconds between full lighting updates."},
    {"Engine.DynamicLightEnvironmentComponent", "NumVolumeVisibilitySamples", "Light environments", I, false, 1, 16,
     "Visibility rays per update."},
    {"Engine.DynamicLightEnvironmentComponent", "bCastShadows", "Light environments", B, true, 0, 0,
     "Character light environments cast shadows."},
    {"Engine.DynamicLightEnvironmentComponent", "bAffectedBySmallDynamicLights", "Light environments", B, false, 0, 0,
     "Small dynamic lights affect characters."},
    {"Engine.DynamicLightEnvironmentComponent", "bSynthesizeSHLight", "Light environments", B, false, 0, 0,
     "Spherical-harmonic secondary light."},
    {"Engine.DynamicLightEnvironmentComponent", "bUseBooleanEnvironmentShadowing", "Light environments", B, false, 0, 0,
     "Cheap boolean environment shadowing."},
    {"Engine.DynamicLightEnvironmentComponent", "bCompositeShadowsFromDynamicLights", "Light environments", B, false, 0,
     0, "Composite dynamic light shadows."},
    {"Engine.DynamicLightEnvironmentComponent", "ShadowDistance", "Light environments", F, false, 0, 20000,
     "Distance up to which the environment casts shadows."},
    {"Engine.DynamicLightEnvironmentComponent", "LightDistance", "Light environments", F, false, 0, 20000,
     "Distance of the synthesised light."},
    {"Engine.LightComponent", "CastDynamicShadows", "Lights", B, true, 0, 0, "Lights cast dynamic shadows."},
    {"Engine.LightComponent", "CastShadows", "Lights", B, true, 0, 0, "Lights cast any shadow."},
    {"Engine.LightComponent", "bRenderLightShafts", "Lights", B, true, 0, 0, "Light shafts (god rays)."},
    {"Engine.LightComponent", "bAllowPreShadow", "Lights", B, true, 0, 0, "Pre-shadows (shadows onto moving objects)."},
    {"Engine.LightComponent", "MaxShadowResolution", "Lights", I, true, 32, 4096, "Per-light shadow map size cap."},
    {"Engine.LightComponent", "ShadowFilterQuality", "Lights", I, true, 0, 2, "0 low, 1 medium, 2 high."},
    {"Engine.DirectionalLightComponent", "NumWholeSceneDynamicShadowCascades", "Lights", I, true, 0, 4,
     "Sun shadow cascades."},
    {"Engine.DirectionalLightComponent", "WholeSceneDynamicShadowRadius", "Lights", F, true, 0, 50000,
     "Sun shadow distance."},
    // world, foliage, captures
    {"Engine.SpeedTreeComponent", "LodLevelOverride", "Foliage", F, true, -1, 1,
     "SpeedTree LOD: -1 automatic, 0..1 forced."},
    {"Engine.SceneCaptureComponent", "bSkipUpdateIfOwnerOccluded", "Scene captures", B, false, 0, 0,
     "Skip render-to-texture captures whose owner is hidden."},
    {"Engine.SceneCaptureComponent", "bSkipUpdateIfTextureUsersOccluded", "Scene captures", B, false, 0, 0,
     "Skip captures nobody on screen uses."},
    {"Engine.SceneCaptureComponent", "MaxUpdateDist", "Scene captures", F, false, 0, 20000,
     "Captures farther than this do not update."},
    {"Engine.SceneCaptureComponent", "SceneLOD", "Scene captures", I, false, 0, 4, "Detail level of captures."},
    {"Engine.WorldInfo", "MaxNumFacturedChunksToSpawnInAFrame", "World", I, false, 0, 64,
     "Fracture chunks spawned per frame."},
    // Scaleform UI
    {"GFxUI.GFxMoviePlayer", "bEnableGammaCorrection", "Scaleform UI movies", B, false, 0, 0,
     "Gamma-correct UI rendering pass."},
    {"GFxUI.GFxMoviePlayer", "bBlurLesserMovies", "Scaleform UI movies", B, false, 0, 0,
     "Blur UI movies behind the top one."},
    {"GFxUI.GFxMoviePlayer", "bIgnoreBlurEffect", "Scaleform UI movies", B, false, 0, 0, "Ignore the blur effect."},
    {"GFxUI.GFxMoviePlayer", "TimingMode", "Scaleform UI movies", I, false, 0, 1,
     "0 = game time, 1 = real time advance."},
};
constexpr int kDefCount = sizeof kDefs / sizeof kDefs[0];

// The value an override starts with when it is first switched on: the performance side.
struct Default {
    const char* prop;
    float v;
};
const Default kDefaults[] = {
    {"bIgnoreControllersWhenNotRendered", 1}, {"bSkipAllUpdateWhenPhysicsAsleep", 1}, {"bUseTickOptimization", 1},
    {"bAutoFreezeClothWhenNotRendered", 1}, {"bAutoFreezeApexClothingWhenNotRendered", 1},
    {"bSkipUpdateDynamicDataDuringTick", 1}, {"bSkipBoundsUpdate", 1}, {"bAllowApproximateOcclusion", 1},
    {"bUseAsOccluder", 1}, {"bUseBooleanEnvironmentShadowing", 1}, {"bSkipUpdateIfOwnerOccluded", 1},
    {"bSkipUpdateIfTextureUsersOccluded", 1}, {"bIgnoreBlurEffect", 1}, {"AnimationLODFrameRate", 15},
    {"AnimationLODDistanceFactor", 0.5f}, {"MaxTimeBeforeForceUpdateTransform", 1}, {"SecondsBeforeInactive", 1},
    {"SystemUpdateMode", 1}, {"UpdateTime_FPS", 30}, {"LODDistanceCheckTime", 0.5f}, {"m_fPerfParticleScale", 0.5f},
    {"InvisibleUpdateTime", 5}, {"MinTimeBetweenFullUpdates", 1}, {"NumVolumeVisibilitySamples", 1},
    {"ShadowDistance", 2000}, {"LightDistance", 2000}, {"MaxShadowResolution", 256},
    {"NumWholeSceneDynamicShadowCascades", 1}, {"WholeSceneDynamicShadowRadius", 4000}, {"LodLevelOverride", -1},
    {"MaxUpdateDist", 2000}, {"SceneLOD", 2}, {"MaxNumFacturedChunksToSpawnInAFrame", 4},
};
static_assert(kDefCount <= 64, "override masks are 64 bit");

struct Live {
    void* cls = nullptr;
    uint32_t off = 0, mask = 0;
    uint8_t width = 4;
    std::unordered_map<void*, uint32_t> originals;
    bool restore = false; // disabled with originals still to put back
};

std::vector<PerfOverride> g_ovr;
Live g_live[kDefCount];
bool g_inited = false;
std::unordered_map<void*, uint64_t> g_class_mask;
size_t g_cursor = 0;
std::deque<void*> g_reattach;
std::unordered_set<void*> g_reattach_set;
std::unordered_map<void*, void*> g_force_update; // class -> UFunction
bool g_queued = false;
ULONGLONG g_pass_at = 0;
int g_passes = 0;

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

uint64_t mask_of_class(void* cls)
{
    auto it = g_class_mask.find(cls);
    if (it != g_class_mask.end())
        return it->second;
    uint64_t m = 0;
    int guard = 0;
    for (void* c = cls; c && guard < 64; c = rdp(static_cast<uint8_t*>(c) + kUStructSuper), ++guard)
        for (int i = 0; i < kDefCount; ++i)
            if (g_live[i].cls == c)
                m |= 1ull << i;
    g_class_mask.emplace(cls, m);
    return m;
}

bool read_val(void* o, int i, uint32_t* bits)
{
    const Live& l = g_live[i];
    uint8_t* at = static_cast<uint8_t*>(o) + l.off;
    if (g_ovr[static_cast<size_t>(i)].type == kScaleBool) {
        uint32_t v = 0;
        if (!rd(at, &v, 4))
            return false;
        *bits = (v & l.mask) ? 1u : 0u;
        return true;
    }
    if (l.width == 1) {
        uint8_t b = 0;
        if (!rd(at, &b, 1))
            return false;
        *bits = b;
        return true;
    }
    return rd(at, bits, 4) != 0;
}

bool write_val(void* o, int i, uint32_t bits)
{
    const Live& l = g_live[i];
    uint8_t* at = static_cast<uint8_t*>(o) + l.off;
    if (g_ovr[static_cast<size_t>(i)].type == kScaleBool) {
        uint32_t v = 0;
        if (!rd(at, &v, 4))
            return false;
        v = bits ? (v | l.mask) : (v & ~l.mask);
        return wr(at, &v, 4) != 0;
    }
    if (l.width == 1) {
        int32_t s;
        std::memcpy(&s, &bits, 4);
        const uint8_t b = static_cast<uint8_t>(s < 0 ? 0 : s > 255 ? 255 : s);
        return wr(at, &b, 1) != 0;
    }
    return wr(at, &bits, 4) != 0;
}

void want_reattach(void* o)
{
    if (g_reattach_set.insert(o).second)
        g_reattach.push_back(o);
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

void* g_actor_component = nullptr;

void do_reattach()
{
    for (int n = 0; n < kReattachPerPump && !g_reattach.empty(); ++n) {
        void* o = g_reattach.front();
        g_reattach.pop_front();
        g_reattach_set.erase(o);
        if (!g_actor_component || !g_api->is_a(o, g_actor_component))
            continue;
        void* cls = g_api->class_of(o);
        void*& fn = g_force_update[cls];
        if (!fn)
            fn = g_api->find_function(o, "ForceUpdate");
        if (!fn)
            continue;
        alignas(16) uint8_t params[32] = {}; // bTransformOnly = false
        CallCtx c{o, fn, params, 0};
        uint32_t code = 0;
        seh_call(call_fn, &c, &code);
    }
}

uint64_t enabled_mask()
{
    uint64_t m = 0;
    for (int i = 0; i < kDefCount; ++i)
        if (g_ovr[static_cast<size_t>(i)].enabled && g_live[i].cls)
            m |= 1ull << i;
    return m;
}

void restore_pending()
{
    for (int i = 0; i < kDefCount; ++i) {
        Live& l = g_live[i];
        if (!l.restore)
            continue;
        for (const auto& kv : l.originals) {
            if (!g_api->is_a(kv.first, l.cls))
                continue;
            write_val(kv.first, i, kv.second);
            if (g_ovr[static_cast<size_t>(i)].reattach)
                want_reattach(kv.first);
        }
        l.originals.clear();
        l.restore = false;
        g_ovr[static_cast<size_t>(i)].applied = 0;
    }
}

// End of a full pass: forget objects that died, recount.
void prune()
{
    for (int i = 0; i < kDefCount; ++i) {
        Live& l = g_live[i];
        for (auto it = l.originals.begin(); it != l.originals.end();) {
            if (g_api->is_a(it->first, l.cls))
                ++it;
            else
                it = l.originals.erase(it);
        }
        g_ovr[static_cast<size_t>(i)].applied = static_cast<int>(l.originals.size());
    }
    // classes come and go with maps; the cache is cheap to rebuild
    if (g_class_mask.size() > 20000)
        g_class_mask.clear();
}

void sweep_slice(uint64_t want)
{
    const size_t n = g_api->object_count();
    if (n == 0)
        return;
    if (g_cursor >= n) {
        g_cursor = 0;
        prune();
        ++g_passes;
        g_pass_at = GetTickCount64();
    }
    const size_t end = g_cursor + kSlice < n ? g_cursor + kSlice : n;
    for (; g_cursor < end; ++g_cursor) {
        void* o = g_api->object_at(g_cursor);
        if (!o)
            continue;
        void* cls = rdp(static_cast<uint8_t*>(o) + kUObjectClass);
        if (!cls)
            continue;
        const uint64_t m = mask_of_class(cls) & want;
        if (!m)
            continue;
        for (int i = 0; i < kDefCount; ++i) {
            if (!(m & (1ull << i)))
                continue;
            const PerfOverride& ov = g_ovr[static_cast<size_t>(i)];
            uint32_t cur = 0;
            if (!read_val(o, i, &cur) || cur == ov.value)
                continue;
            Live& l = g_live[i];
            if (l.originals.find(o) == l.originals.end())
                l.originals.emplace(o, cur);
            if (write_val(o, i, ov.value) && ov.reattach)
                want_reattach(o);
        }
    }
}

void job(void*)
{
    g_queued = false;
    try {
        restore_pending();
        const uint64_t want = enabled_mask();
        if (want)
            sweep_slice(want);
        do_reattach();
        bool pending_restore = false;
        for (const Live& l : g_live)
            pending_restore |= l.restore;
        if (want || !g_reattach.empty() || pending_restore)
            perf_overrides_kick();
    } catch (...) {
    }
}

} // namespace

bool perf_overrides_init()
{
    if (g_inited)
        return true;
    if (g_ovr.empty()) {
        for (const Def& d : kDefs) {
            PerfOverride o;
            o.cls = d.cls;
            o.prop = d.prop;
            o.group = d.group;
            o.desc = d.desc;
            o.type = d.type;
            o.reattach = d.reattach;
            o.has_range = d.lo != d.hi;
            o.lo = d.lo;
            o.hi = d.hi;
            float v = d.type == kScaleBool ? 0.0f : d.lo;
            for (const Default& df : kDefaults)
                if (std::strcmp(df.prop, d.prop) == 0)
                    v = df.v;
            if (d.type == kScaleFloat) {
                std::memcpy(&o.value, &v, 4);
            } else {
                const int32_t iv = static_cast<int32_t>(v);
                std::memcpy(&o.value, &iv, 4);
            }
            g_ovr.push_back(std::move(o));
        }
    }
    if (!g_api->engine())
        return false;
    g_actor_component = g_api->find_class("Engine.ActorComponent");
    int ok = 0;
    for (int i = 0; i < kDefCount; ++i) {
        Live& l = g_live[i];
        PerfOverride& o = g_ovr[static_cast<size_t>(i)];
        l.cls = g_api->find_class(kDefs[i].cls);
        TempestField f;
        if (!l.cls || !g_api->field(l.cls, kDefs[i].prop, &f)) {
            l.cls = nullptr;
            continue;
        }
        const bool is_byte = std::strncmp(f.kind, "byte", sizeof f.kind) == 0;
        const bool is_bool = std::strncmp(f.kind, "bool", sizeof f.kind) == 0;
        if ((o.type == kScaleBool) != is_bool || (is_bool && !f.bit_mask)) {
            l.cls = nullptr;
            continue;
        }
        l.off = f.offset;
        l.mask = f.bit_mask;
        l.width = is_byte ? 1 : 4;
        o.resolved = true;
        ++ok;
    }
    g_class_mask.clear();
    g_inited = true;
    logf("perf: %d/%d content overrides resolved", ok, kDefCount);
    return true;
}

std::vector<PerfOverride>& perf_overrides()
{
    if (g_ovr.empty())
        perf_overrides_init();
    return g_ovr;
}

void perf_override_set(int i, bool enabled, uint32_t value)
{
    if (i < 0 || i >= kDefCount || static_cast<size_t>(i) >= g_ovr.size())
        return;
    PerfOverride& o = g_ovr[static_cast<size_t>(i)];
    if (!o.resolved)
        return;
    if (o.enabled && !enabled)
        g_live[i].restore = true;
    o.enabled = enabled;
    o.value = value;
    perf_overrides_kick();
}

void perf_overrides_kick()
{
    if (g_queued || !g_api)
        return;
    g_queued = g_api->queue(g_mod, job, nullptr) != 0;
}

std::string perf_overrides_status()
{
    int on = 0;
    for (const PerfOverride& o : g_ovr)
        on += o.enabled;
    char b[160];
    std::snprintf(b, sizeof b, "%d active, %d full sweeps, %d re-attaches queued", on, g_passes,
                  static_cast<int>(g_reattach.size()));
    return b;
}
