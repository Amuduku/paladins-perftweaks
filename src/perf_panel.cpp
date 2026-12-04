// The Performance panel (F7 / "perf"): every knob perf_backend.cpp found, live.
//
// The window body runs inside the overlay frame. It never touches the engine's settings
// directly: edits are collected (a slider applies on release, a checkbox at once) and
// the apply runs as a queued job at the next pump, outside any frame - ApplyNewSettings
// flushes the render thread.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include "perf_panel.h"

#include "api.h"
#include "perf_backend.h"
#include "perf_overrides.h"
#include "scale.h"

#include <imgui.h>

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cfloat>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

std::atomic<bool> g_perf_open{false};

namespace {

const ImVec4 kRed(1.0f, 0.4f, 0.4f, 1.0f);
const ImVec4 kGreen(0.45f, 0.9f, 0.45f, 1.0f);
const ImVec4 kGrey(0.6f, 0.6f, 0.6f, 1.0f);
const ImVec4 kChanged(1.0f, 0.8f, 0.3f, 1.0f);

// ------------------------------------------------------------------ model

struct Row {
    uint32_t edit = 0;
    uint32_t launch = 0;
    bool have_launch = false;
    bool dirty = false;
    bool avail = false;
};

struct Tex {
    int32_t v[4] = {}; // min, max, pack, bias (mips / bias)
    int32_t launch[4] = {};
    bool dirty[4] = {};
};

struct Model {
    bool ready = false;
    std::string why;
    std::vector<Row> rows;
    Tex tex[kScaleTexCount];
    bool tex_ok = false;
    bool limits_ok = false;
    int32_t max_mips[kScaleTexCount] = {};
    int32_t min_bias[kScaleTexCount] = {};
    bool live_apply = true;
    bool apply_requested = false;
    bool job_queued = false;
    std::string status;
    bool status_bad = false;
    // UI state
    char search[64] = {};
    char profile_name[64] = {};
    char import_path[260] = {};
    int profile_sel = -1;
    std::vector<std::string> profiles;
    ULONGLONG profiles_at = 0;
    int preset = 0;
    int cap_size = 5; // 32
    bool cap_hud = false;
    ULONGLONG confirm_save = 0, confirm_delete = 0;
};
Model g;

uint32_t g_key_id = 0;

void set_status(const std::string& s, bool bad)
{
    g.status = s;
    g.status_bad = bad;
}

bool read_tex(uint8_t* snap)
{
    return scale_snapshot(snap);
}

int32_t tex_word(const uint8_t* snap, int i, uint32_t field)
{
    int32_t v;
    std::memcpy(&v, snap + kScaleTexBase + i * kScaleTexStride + field, 4);
    return v;
}

const uint32_t kTexField[4] = {kTexMin, kTexMax, kTexPackMax, kTexBias};

// Values that are not being edited follow the game (another tool, the video menu).
void sync_from_game()
{
    const auto& items = perf_items();
    if (g.rows.size() != items.size())
        g.rows.resize(items.size());
    // Object properties and ini keys cost lookups: 4 times a second is plenty.
    static ULONGLONG heavy_at = 0;
    const ULONGLONG now = GetTickCount64();
    const bool heavy = now - heavy_at >= 250;
    if (heavy)
        heavy_at = now;
    for (size_t i = 0; i < items.size(); ++i) {
        Row& r = g.rows[i];
        if (!heavy && r.have_launch && (items[i].src == PerfSrc::Prop || items[i].src == PerfSrc::Ini))
            continue;
        uint32_t bits = 0;
        r.avail = perf_read(items[i], &bits);
        if (!r.avail)
            continue;
        if (!r.have_launch) {
            r.launch = bits;
            r.have_launch = true;
        }
        if (!r.dirty)
            r.edit = bits;
    }
    static uint8_t snap[kScaleDataBytes];
    g.tex_ok = read_tex(snap);
    if (g.tex_ok) {
        static bool launched = false;
        for (int i = 0; i < kScaleTexCount; ++i)
            for (int k = 0; k < 4; ++k) {
                const int32_t v = tex_word(snap, i, kTexField[k]);
                if (!launched)
                    g.tex[i].launch[k] = v;
                if (!g.tex[i].dirty[k])
                    g.tex[i].v[k] = v;
            }
        launched = true;
        if (!g.limits_ok)
            g.limits_ok = scale_tex_limits(g.max_mips, g.min_bias);
    }
}

int pending_count()
{
    int n = 0;
    for (const Row& r : g.rows)
        n += r.dirty;
    for (const Tex& t : g.tex)
        for (bool d : t.dirty)
            n += d;
    return n;
}

int32_t tex_cap_mips(int i)
{
    return g.limits_ok ? g.max_mips[i] : g.tex[i].launch[1];
}

int32_t tex_min_bias(int i)
{
    return g.limits_ok ? g.min_bias[i] : g.tex[i].launch[3];
}

// ------------------------------------------------------------------ jobs (next pump)

void apply_job(void*)
{
    try {
        g.job_queued = false;
        const auto& items = perf_items();
        std::vector<PerfEdit> edits;
        for (size_t i = 0; i < g.rows.size() && i < items.size(); ++i)
            if (g.rows[i].dirty)
                edits.push_back({static_cast<int>(i), g.rows[i].edit});
        std::vector<std::pair<uint32_t, uint32_t>> tex;
        for (int i = 0; i < kScaleTexCount; ++i) {
            Tex& t = g.tex[i];
            // keep min <= max <= limit and bias >= the game's floor: anything else
            // makes ApplyNewSettings reset every group
            t.v[1] = std::min(t.v[1], tex_cap_mips(i));
            t.v[2] = std::min(t.v[2], tex_cap_mips(i));
            t.v[0] = std::min(t.v[0], t.v[1]);
            t.v[3] = std::max(t.v[3], tex_min_bias(i));
            for (int k = 0; k < 4; ++k)
                if (t.dirty[k])
                    tex.push_back({kScaleTexBase + i * kScaleTexStride + kTexField[k], static_cast<uint32_t>(t.v[k])});
        }
        if (edits.empty() && tex.empty())
            return;
        const std::string err = perf_write(edits, tex);
        for (Row& r : g.rows)
            r.dirty = false;
        for (Tex& t : g.tex)
            for (bool& d : t.dirty)
                d = false;
        // what the game kept
        sync_from_game();
        int rejected = 0;
        for (const auto& c : tex) {
            const int i = static_cast<int>((c.first - kScaleTexBase) / kScaleTexStride);
            const int k = static_cast<int>(((c.first - kScaleTexBase) % kScaleTexStride) / 4);
            if (k < 4 && static_cast<uint32_t>(g.tex[i].v[k]) != c.second)
                ++rejected;
        }
        char b[160];
        std::snprintf(b, sizeof b, "applied %d setting(s), %d texture value(s)%s", static_cast<int>(edits.size()),
                      static_cast<int>(tex.size()), rejected ? " - the game reset texture groups" : "");
        set_status(err.empty() ? b : std::string(b) + " | " + err, !err.empty() || rejected);
        logf("perf: %s", g.status.c_str());
    } catch (...) {
        set_status("apply failed (exception)", true);
    }
}

void request_apply()
{
    g.apply_requested = true;
}

void save_job(void*)
{
    try {
        const std::string err = perf_save_all();
        set_status(err.empty() ? "saved to ChaosSystemSettings.ini / ChaosEngine.ini / class configs" : "save: " + err,
                   !err.empty());
    } catch (...) {
        set_status("save failed (exception)", true);
    }
}

std::string g_exec_cmd;
void exec_job(void*)
{
    try {
        set_status(g_exec_cmd + ": " + perf_exec(g_exec_cmd.c_str()), false);
    } catch (...) {
        set_status("exec failed (exception)", true);
    }
}

void queue(void (*fn)(void*))
{
    g_api->queue(g_mod, fn, nullptr);
}

void refresh_job(void*)
{
    perf_refresh_objects();
    set_status("objects re-scanned", false);
}

// ------------------------------------------------------------------ presets & profiles

// The competitive config the panel was built from (the user's tool-generated ini),
// without the display-mode keys.
const char kCompetitive[] =
    "MaxActiveDecals=10 StaticDecals=true DynamicDecals=true UnbatchedDecals=true DecalCullDistanceScale=0.4 "
    "DynamicLights=true DynamicShadows=true LightEnvironmentShadows=false CompositeDynamicLights=false "
    "SHSecondaryLighting=false DirectionalLightmaps=true MotionBlur=false MotionBlurPause=true MotionBlurSkinning=1 "
    "DepthOfField=false AmbientOcclusion=false Bloom=false bAllowLightShafts=false Distortion=false "
    "FilteredDistortion=false DropParticleDistortion=true bAllowDownsampledTranslucency=true SpeedTreeLeaves=false "
    "SpeedTreeFronds=false OnlyStreamInTextures=false LensFlares=false FogVolumes=false FloatingPointRenderTargets=true "
    "OneFrameThreadLag=true UseVsync=false AllowDoubleRenderFrames=false ModulatedShadowStartFadeDistance=0 "
    "ModulatedShadowFullyFadeDistance=0 VsyncPresentInterval=1 UseCinematicMipCalculations=true bUseTripleBuffering=false "
    "UpscaleScreenPercentage=true MeshScreenPixelAreaThreshold=256 OctreeScreenPixelAreaThreshold=512 "
    "AllowRadialBlur=false bAllowTexturePack=true AllowSubsurfaceScattering=false AllowImageReflections=false "
    "AllowImageReflectionShadowing=true bAllowSeparateTranslucency=false bAllowPostprocessMLAA=false "
    "bAllowHighQualityMaterials=false MaxFilterBlurSampleCount=16 SkeletalMeshLODBias=10 ParticleLODBias=10 DetailMode=0 "
    "MaxDrawDistanceScale=0.8 ShadowFilterQualityBias=-1 MaxAnisotropy=0 MaxMultisamples=1 bAllowD3D9MSAA=false "
    "bAllowTemporalAA=false MinShadowResolution=32 MinPreShadowResolution=8 MaxShadowResolution=256 "
    "MaxWholeSceneDominantShadowResolution=256 ShadowFadeResolution=128 PreShadowFadeResolution=16 ScreenPercentage=100 "
    "bEnableBranchingPCFShadows=false bAllowHardwareShadowFiltering=false bEnableForegroundShadowsOnWorld=false "
    "bEnableForegroundSelfShadowing=false bAllowWholeSceneDominantShadows=false bUseConservativeShadowBounds=true "
    "HighPrecisionGBuffers=false AllowPerFrameSleep=true AllowPerFrameYield=true bAllowRagdolling=true "
    "bAllowParticleSystemPerfBias=true bAllowPerfThrottling=false StaticMeshLODBias=10 bAllowDropShadows=false "
    "SpeedTreeLODBias=2 bUseLowQualMaterials=true FXAAQuality=0 AllowScreenDoorFade=false AllowScreenDoorLODFading=false "
    "bAllowFog=false MaterialQualityLevel=1 SpeedTreeWind=false";

const char kMaxFps[] = "DynamicShadows=false LightEnvironmentShadows=false bAllowDropShadows=false "
                       "AllowImageReflectionShadowing=false";

void set_item(int idx, uint32_t bits)
{
    if (idx < 0 || idx >= static_cast<int>(g.rows.size()) || perf_items()[static_cast<size_t>(idx)].blocked)
        return;
    g.rows[static_cast<size_t>(idx)].edit = bits;
    g.rows[static_cast<size_t>(idx)].dirty = true;
}

int apply_pairs(const char* pairs, const char* prefix)
{
    int n = 0;
    std::string s = pairs;
    size_t pos = 0;
    while (pos < s.size()) {
        size_t sp = s.find(' ', pos);
        if (sp == std::string::npos)
            sp = s.size();
        const std::string kv = s.substr(pos, sp - pos);
        pos = sp + 1;
        const size_t eq = kv.find('=');
        if (eq == std::string::npos)
            continue;
        const int idx = perf_find(std::string(prefix) + kv.substr(0, eq));
        uint32_t bits = 0;
        if (idx >= 0 && perf_parse(perf_items()[static_cast<size_t>(idx)], kv.substr(eq + 1), &bits)) {
            set_item(idx, bits);
            ++n;
        }
    }
    return n;
}

void tex_cap_all(int32_t mips, bool hud)
{
    for (int i = 0; i < kScaleTexCount; ++i) {
        if (!hud && scale_tex_spared(i))
            continue;
        Tex& t = g.tex[i];
        for (int k = 0; k < 3; ++k)
            if (t.v[k] > mips) {
                t.v[k] = mips;
                t.dirty[k] = true;
            }
    }
}

void tex_reset_launch()
{
    for (Tex& t : g.tex)
        for (int k = 0; k < 4; ++k)
            if (t.v[k] != t.launch[k]) {
                t.v[k] = t.launch[k];
                t.dirty[k] = true;
            }
}

void reset_all_launch()
{
    for (size_t i = 0; i < g.rows.size(); ++i) {
        Row& r = g.rows[i];
        if (r.have_launch && r.edit != r.launch && !perf_items()[i].blocked && !perf_items()[i].startup)
            set_item(static_cast<int>(i), r.launch);
    }
    tex_reset_launch();
}

const char* const kPresets[] = {"Launch values", "Competitive (your config)", "Max FPS",
                                "Max FPS + 32px textures"};

void apply_preset(int p)
{
    if (p == 0) {
        reset_all_launch();
    } else {
        apply_pairs(kCompetitive, "sys:");
        if (p >= 2) {
            apply_pairs(kMaxFps, "sys:");
            // off-screen work that never shows: skeletons, anim trees, cloth, per-bone blur
            static const char* const kOff[] = {"bUpdateSkelWhenNotRendered", "bTickAnimNodesWhenNotRendered",
                                               "bPerBoneMotionBlur", "bEnableClothSimulation",
                                               "c_bUpdateSkelMeshWhenNotRendered"};
            static const char* const kOn[] = {"bIgnoreControllersWhenNotRendered", "bAutoFreezeClothWhenNotRendered",
                                              "bAutoFreezeApexClothingWhenNotRendered", "bSkipAllUpdateWhenPhysicsAsleep"};
            auto& ovr = perf_overrides();
            for (size_t i = 0; i < ovr.size(); ++i) {
                for (const char* n : kOff)
                    if (ovr[i].prop == n)
                        perf_override_set(static_cast<int>(i), true, 0);
                for (const char* n : kOn)
                    if (ovr[i].prop == n)
                        perf_override_set(static_cast<int>(i), true, 1);
            }
        }
        if (p == 3)
            tex_cap_all(5, false);
    }
    request_apply();
}

std::string tex_text(int i)
{
    const Tex& t = g.tex[i];
    char b[64];
    auto sz = [](int32_t m) { return 1 << std::max(0, std::min(13, m)); };
    std::snprintf(b, sizeof b, "%d,%d,%d,%d", sz(t.v[0]), sz(t.v[1]), sz(t.v[2]), t.v[3]);
    return b;
}

int32_t mips_of(long size)
{
    int32_t m = 0;
    while (m < 14 && (1L << m) < size)
        ++m;
    return m;
}

void save_profile(const std::string& name)
{
    PerfProfileData d;
    const auto& items = perf_items();
    for (size_t i = 0; i < items.size(); ++i) {
        const Row& r = g.rows[i];
        if (!r.avail || items[i].blocked)
            continue;
        d.values.push_back({items[i].key, perf_format(items[i], r.edit)});
    }
    for (int i = 0; i < kScaleTexCount; ++i)
        d.values.push_back({std::string("tex:") + scale_tex_name(i), tex_text(i)});
    for (const PerfOverride& o : perf_overrides()) {
        if (!o.resolved)
            continue;
        PerfItem fake;
        fake.type = o.type;
        d.values.push_back({"ovr:" + o.cls + "." + o.prop, o.enabled ? perf_format(fake, o.value) : "off"});
    }
    const std::string err = perf_profile_write(name, d);
    set_status(err.empty() ? "saved profile " + name : err, !err.empty());
    g.profiles_at = 0;
}

void load_profile(const std::string& path_or_name)
{
    PerfProfileData d;
    std::string err;
    if (!perf_profile_read(path_or_name, &d, &err)) {
        set_status(err, true);
        return;
    }
    int n = 0, unknown = 0;
    for (const auto& kv : d.values) {
        if (_strnicmp(kv.first.c_str(), "tex:", 4) == 0) {
            const std::string group = kv.first.substr(4);
            for (int i = 0; i < kScaleTexCount; ++i) {
                if (_stricmp(scale_tex_name(i), group.c_str()) != 0)
                    continue;
                long v[4] = {-1, -1, -1, -1};
                int got = 0;
                bool bias_keep = false;
                const char* p = kv.second.c_str();
                for (int k = 0; k < 4 && *p; ++k) {
                    while (*p == ' ')
                        ++p;
                    if (k == 3 && std::strncmp(p, "keep", 4) == 0) {
                        bias_keep = true;
                        break;
                    }
                    char* end = nullptr;
                    v[k] = std::strtol(p, &end, 10);
                    if (end == p)
                        break;
                    ++got;
                    p = *end == ',' ? end + 1 : end;
                }
                if (got >= 3) {
                    Tex& t = g.tex[i];
                    const int32_t want[4] = {mips_of(v[0]), mips_of(v[1]), mips_of(v[2]),
                                             got == 4 && !bias_keep ? static_cast<int32_t>(v[3]) : t.v[3]};
                    for (int k = 0; k < 4; ++k)
                        if (t.v[k] != want[k]) {
                            t.v[k] = want[k];
                            t.dirty[k] = true;
                        }
                    ++n;
                }
            }
            continue;
        }
        if (_strnicmp(kv.first.c_str(), "ovr:", 4) == 0) {
            auto& ovr = perf_overrides();
            bool found = false;
            for (size_t i = 0; i < ovr.size(); ++i) {
                if (_stricmp(("ovr:" + ovr[i].cls + "." + ovr[i].prop).c_str(), kv.first.c_str()) != 0)
                    continue;
                found = true;
                if (_stricmp(kv.second.c_str(), "off") == 0) {
                    perf_override_set(static_cast<int>(i), false, ovr[i].value);
                } else {
                    PerfItem fake;
                    fake.type = ovr[i].type;
                    uint32_t v = 0;
                    if (perf_parse(fake, kv.second, &v))
                        perf_override_set(static_cast<int>(i), true, v);
                }
                ++n;
            }
            unknown += !found;
            continue;
        }
        const int idx = perf_find(kv.first);
        uint32_t bits = 0;
        if (idx >= 0 && perf_parse(perf_items()[static_cast<size_t>(idx)], kv.second, &bits)) {
            set_item(idx, bits);
            ++n;
        } else {
            ++unknown;
        }
    }
    request_apply();
    char b[128];
    std::snprintf(b, sizeof b, "loaded %d value(s)%s", n, unknown ? " (some keys unknown on this build)" : "");
    set_status(b, false);
}

// ------------------------------------------------------------------ widgets

void help_marker(const std::string& text)
{
    if (text.empty())
        return;
    if (ImGui::IsItemHovered()) {
        ImGui::BeginTooltip();
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 32.0f);
        ImGui::TextUnformatted(text.c_str());
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }
}

bool matches(const PerfItem& it, const char* filter)
{
    if (!filter || !*filter)
        return true;
    auto has = [&](const std::string& s) {
        auto lo = [](char c) { return static_cast<char>(std::tolower(static_cast<unsigned char>(c))); };
        std::string a = s, b = filter;
        std::transform(a.begin(), a.end(), a.begin(), lo);
        std::transform(b.begin(), b.end(), b.begin(), lo);
        return a.find(b) != std::string::npos;
    };
    return has(it.label) || has(it.group) || has(it.desc);
}

bool matches_override(const PerfOverride& o)
{
    if (!g.search[0])
        return true;
    PerfItem fake;
    fake.label = o.prop;
    fake.group = o.cls + " " + o.group;
    fake.desc = o.desc;
    return matches(fake, g.search);
}

void item_row(size_t i)
{
    const PerfItem& it = perf_items()[i];
    Row& r = g.rows[i];
    ImGui::PushID(static_cast<int>(i));
    ImGui::TableNextRow();
    ImGui::TableSetColumnIndex(0);
    const bool changed = r.have_launch && r.edit != r.launch;
    if (changed)
        ImGui::TextColored(kChanged, "%s", it.label.c_str());
    else
        ImGui::TextUnformatted(it.label.c_str());
    std::string tip = it.desc;
    if (r.have_launch)
        tip += (tip.empty() ? "" : "\n\n") + std::string("At launch: ") + perf_format(it, r.launch);
    if (it.startup)
        tip += "\nRead only at startup: written to ChaosEngine.ini, takes effect next launch.";
    if (it.blocked)
        tip += "\nDisplay mode: change it in the game's video options.";
    help_marker(tip);

    ImGui::TableSetColumnIndex(1);
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (!r.avail && !it.startup) {
        ImGui::TextDisabled(it.src == PerfSrc::Prop ? "no object (join a match / range)" : "unavailable");
    } else {
        if (it.blocked)
            ImGui::BeginDisabled();
        bool edited = false, commit = false;
        if (it.type == kScaleBool) {
            bool b = r.edit != 0;
            if (ImGui::Checkbox("##v", &b)) {
                r.edit = b ? 1u : 0u;
                edited = commit = true;
            }
        } else if (it.type == kScaleInt) {
            int32_t v;
            std::memcpy(&v, &r.edit, 4);
            if (it.has_range)
                edited = ImGui::SliderInt("##v", &v, static_cast<int>(it.lo), static_cast<int>(it.hi));
            else
                edited = ImGui::InputInt("##v", &v);
            commit = ImGui::IsItemDeactivatedAfterEdit() || (!it.has_range && edited && !ImGui::IsItemActive());
            if (edited)
                std::memcpy(&r.edit, &v, 4);
        } else {
            float v;
            std::memcpy(&v, &r.edit, 4);
            if (it.has_range)
                edited = ImGui::SliderFloat("##v", &v, it.lo, it.hi, "%.3g");
            else
                edited = ImGui::InputFloat("##v", &v, 0.0f, 0.0f, "%.4g");
            commit = ImGui::IsItemDeactivatedAfterEdit();
            if (edited)
                std::memcpy(&r.edit, &v, 4);
        }
        if (edited)
            r.dirty = true;
        if (commit && g.live_apply)
            request_apply();
        if (it.blocked)
            ImGui::EndDisabled();
    }

    ImGui::TableSetColumnIndex(2);
    if (changed && !it.blocked && !it.startup) {
        if (ImGui::SmallButton("reset")) {
            r.edit = r.launch;
            r.dirty = true;
            if (g.live_apply)
                request_apply();
        }
    } else if (it.startup) {
        ImGui::TextDisabled("next launch");
    }
    ImGui::PopID();
}

void item_table(const std::vector<size_t>& idx)
{
    if (idx.empty())
        return;
    if (ImGui::BeginTable("##items", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("name", ImGuiTableColumnFlags_WidthStretch, 0.55f);
        ImGui::TableSetupColumn("value", ImGuiTableColumnFlags_WidthStretch, 0.35f);
        ImGui::TableSetupColumn("act", ImGuiTableColumnFlags_WidthFixed, 80.0f);
        for (size_t i : idx)
            item_row(i);
        ImGui::EndTable();
    }
}

// Rows of one tab, grouped under their source headings.
void item_groups(PerfTab tab, const char* filter)
{
    const auto& items = perf_items();
    std::vector<std::string> groups;
    for (const PerfItem& it : items)
        if ((tab == PerfTab::Count || it.tab == tab) && matches(it, filter) &&
            std::find(groups.begin(), groups.end(), it.group) == groups.end())
            groups.push_back(it.group);
    for (const std::string& grp : groups) {
        std::vector<size_t> idx;
        for (size_t i = 0; i < items.size(); ++i)
            if ((tab == PerfTab::Count || items[i].tab == tab) && items[i].group == grp && matches(items[i], filter))
                idx.push_back(i);
        ImGui::Spacing();
        ImGui::TextColored(kGrey, "%s  (%d)", grp.c_str(), static_cast<int>(idx.size()));
        ImGui::Separator();
        ImGui::PushID(grp.c_str());
        item_table(idx);
        ImGui::PopID();
    }
}

const char* const kSizes[] = {"1",   "2",   "4",    "8",    "16",   "32",   "64",
                              "128", "256", "512", "1024", "2048", "4096", "8192"};

bool size_combo(const char* id, int32_t* mips, int32_t max_mips)
{
    bool changed = false;
    const int32_t cur = std::max(0, std::min(13, *mips));
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::BeginCombo(id, kSizes[cur])) {
        for (int32_t m = 0; m <= std::min(13, max_mips); ++m) {
            if (ImGui::Selectable(kSizes[m], m == cur)) {
                *mips = m;
                changed = true;
            }
        }
        ImGui::EndCombo();
    }
    return changed;
}

void texture_groups()
{
    ImGui::Spacing();
    ImGui::TextColored(kGrey, "Texture LOD groups (%s)", g.limits_ok ? "upper limits from the game's own table"
                                                                     : "upper limits: values at launch");
    ImGui::Separator();
    if (!g.tex_ok) {
        ImGui::TextDisabled("texture groups unavailable");
        return;
    }
    ImGui::TextUnformatted("Cap all at");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(90.0f);
    if (ImGui::BeginCombo("##capsize", kSizes[g.cap_size])) {
        for (int m = 0; m <= 13; ++m)
            if (ImGui::Selectable(kSizes[m], m == g.cap_size))
                g.cap_size = m;
        ImGui::EndCombo();
    }
    ImGui::SameLine();
    ImGui::Checkbox("include HUD / UI / LUT groups", &g.cap_hud);
    ImGui::SameLine();
    if (ImGui::Button("Cap")) {
        tex_cap_all(g.cap_size, g.cap_hud);
        if (g.live_apply)
            request_apply();
    }
    ImGui::SameLine();
    if (ImGui::Button("Launch values##tex")) {
        tex_reset_launch();
        if (g.live_apply)
            request_apply();
    }
    if (ImGui::BeginTable("##tex", 6, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("Group");
        ImGui::TableSetupColumn("Min");
        ImGui::TableSetupColumn("Max");
        ImGui::TableSetupColumn("Pack max");
        ImGui::TableSetupColumn("LOD bias");
        ImGui::TableSetupColumn("Limit");
        ImGui::TableHeadersRow();
        for (int i = 0; i < kScaleTexCount; ++i) {
            Tex& t = g.tex[i];
            ImGui::PushID(i);
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            bool changed = false;
            for (int k = 0; k < 4; ++k)
                changed |= t.v[k] != t.launch[k];
            if (changed)
                ImGui::TextColored(kChanged, "%s", scale_tex_name(i));
            else
                ImGui::TextUnformatted(scale_tex_name(i));
            if (scale_tex_spared(i))
                help_marker("HUD, menus, crosshair, render targets or color grading: lowering this shows on screen.");
            const int32_t cap = tex_cap_mips(i);
            bool commit = false;
            ImGui::TableSetColumnIndex(1);
            if (size_combo("##min", &t.v[0], t.v[1])) {
                t.dirty[0] = true;
                commit = true;
            }
            ImGui::TableSetColumnIndex(2);
            if (size_combo("##max", &t.v[1], cap)) {
                t.dirty[1] = true;
                if (t.v[0] > t.v[1]) {
                    t.v[0] = t.v[1];
                    t.dirty[0] = true;
                }
                commit = true;
            }
            ImGui::TableSetColumnIndex(3);
            if (size_combo("##pack", &t.v[2], cap)) {
                t.dirty[2] = true;
                commit = true;
            }
            ImGui::TableSetColumnIndex(4);
            ImGui::SetNextItemWidth(-FLT_MIN);
            int bias = t.v[3];
            if (ImGui::SliderInt("##bias", &bias, tex_min_bias(i), tex_min_bias(i) + 12)) {
                t.v[3] = bias;
                t.dirty[3] = true;
            }
            if (ImGui::IsItemDeactivatedAfterEdit())
                commit = true;
            help_marker("Higher bias = lower resolution. The game resets every group if one goes below its floor.");
            ImGui::TableSetColumnIndex(5);
            ImGui::TextDisabled("%s / bias >= %d", kSizes[std::max(0, std::min(13, cap))], tex_min_bias(i));
            if (commit && g.live_apply)
                request_apply();
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
}

void exec_button(const char* label, const char* cmd, const char* tip)
{
    if (ImGui::Button(label)) {
        g_exec_cmd = cmd;
        queue(exec_job);
    }
    help_marker(tip);
}

void frame_extras()
{
    ImGui::Spacing();
    ImGui::TextColored(kGrey, "Engine commands still in the shipping build");
    ImGui::Separator();
    exec_button("Toggle dynamic resolution", "TOGGLEDYNAMICRES",
                "PComDynamicResolutionScaler: scales ScreenPercentage with frame time.");
    ImGui::SameLine();
    exec_button("Disable dynamic resolution", "DISABLEDYNAMICRES", "Turns the dynamic resolution scaler off.");
    exec_button("Toggle double render", "TOGGLEDOUBLERENDER", "AllowDoubleRenderFrames + VsyncPresentInterval.");
    ImGui::SameLine();
    exec_button("Scaleform GC", "GFXFORCEGC", "Forces a Scaleform (UI) garbage collection.");
    ImGui::SameLine();
    exec_button("Toggle Scaleform deferred context", "GFXTOGGLEDEFERREDCONTEXT",
                "Scaleform UI rendering on a deferred D3D11 context.");
}

void engine_extras()
{
    ImGui::Spacing();
    if (ImGui::Button("Re-scan objects"))
        queue(refresh_job);
    help_marker("Config objects are found again (after a map change they are new objects).");
    ImGui::SameLine();
    ImGui::TextDisabled("(hover for the objects found)");
    help_marker(perf_objects_summary());
}

void override_row(int i)
{
    PerfOverride& o = perf_overrides()[static_cast<size_t>(i)];
    ImGui::PushID(1000 + i);
    ImGui::TableNextRow();
    ImGui::TableSetColumnIndex(0);
    bool en = o.enabled;
    if (ImGui::Checkbox("##en", &en))
        perf_override_set(i, en, o.value);
    ImGui::SameLine();
    if (o.enabled)
        ImGui::TextColored(kChanged, "%s", o.prop.c_str());
    else
        ImGui::TextUnformatted(o.prop.c_str());
    help_marker(o.desc + "\n\n" + o.cls + "." + o.prop +
                (o.reattach ? "\nRe-attaches each object so the change reaches its render proxy." : "") +
                "\nUnticking puts every object's own value back.");
    ImGui::TableSetColumnIndex(1);
    ImGui::SetNextItemWidth(-FLT_MIN);
    uint32_t v = o.value;
    bool commit = false;
    if (o.type == kScaleBool) {
        bool b = v != 0;
        if (ImGui::Checkbox("##v", &b)) {
            v = b ? 1u : 0u;
            commit = true;
        }
    } else if (o.type == kScaleInt) {
        int32_t iv;
        std::memcpy(&iv, &v, 4);
        if (o.has_range ? ImGui::SliderInt("##v", &iv, static_cast<int>(o.lo), static_cast<int>(o.hi))
                        : ImGui::InputInt("##v", &iv))
            std::memcpy(&v, &iv, 4);
        commit = ImGui::IsItemDeactivatedAfterEdit();
        o.value = v; // the slider shows the edit; the sweep picks it up on commit
    } else {
        float fv;
        std::memcpy(&fv, &v, 4);
        if (o.has_range ? ImGui::SliderFloat("##v", &fv, o.lo, o.hi, "%.3g") : ImGui::InputFloat("##v", &fv))
            std::memcpy(&v, &fv, 4);
        commit = ImGui::IsItemDeactivatedAfterEdit();
        o.value = v;
    }
    if (commit || (o.type == kScaleBool && v != o.value))
        perf_override_set(i, o.enabled, v);
    ImGui::TableSetColumnIndex(2);
    if (o.enabled)
        ImGui::TextDisabled("%d obj", o.applied);
    ImGui::PopID();
}

void content_overrides()
{
    perf_overrides_init();
    auto& ovr = perf_overrides();
    ImGui::TextWrapped("Values baked into the game's content, forced on every live object of the class (and the class "
                       "defaults, so new spawns follow). Untick to restore.");
    ImGui::TextColored(kGrey, "%s", perf_overrides_status().c_str());
    std::vector<std::string> groups;
    for (const PerfOverride& o : ovr)
        if (o.resolved && matches_override(o) && std::find(groups.begin(), groups.end(), o.group) == groups.end())
            groups.push_back(o.group);
    for (const std::string& grp : groups) {
        ImGui::Spacing();
        ImGui::TextColored(kGrey, "%s", grp.c_str());
        ImGui::Separator();
        ImGui::PushID(grp.c_str());
        if (ImGui::BeginTable("##ovr", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
            ImGui::TableSetupColumn("name", ImGuiTableColumnFlags_WidthStretch, 0.55f);
            ImGui::TableSetupColumn("value", ImGuiTableColumnFlags_WidthStretch, 0.35f);
            ImGui::TableSetupColumn("n", ImGuiTableColumnFlags_WidthFixed, 80.0f);
            for (size_t i = 0; i < ovr.size(); ++i)
                if (ovr[i].resolved && ovr[i].group == grp && matches_override(ovr[i]))
                    override_row(static_cast<int>(i));
            ImGui::EndTable();
        }
        ImGui::PopID();
    }
    int unresolved = 0;
    for (const PerfOverride& o : ovr)
        unresolved += !o.resolved;
    if (unresolved)
        ImGui::TextDisabled("%d override(s) not on this build / not loaded yet", unresolved);
}

void header()
{
    const int pending = pending_count();
    if (!g.status.empty())
        ImGui::TextColored(g.status_bad ? kRed : kGreen, "%s", g.status.c_str());
    else
        ImGui::TextColored(kGrey, "%d settings found. Hover a name for what it does.",
                           static_cast<int>(perf_items().size()) + kScaleTexCount * 4);
    ImGui::Checkbox("Apply live", &g.live_apply);
    help_marker("On: a change applies when you release the control. Off: collect changes, then Apply.");
    ImGui::SameLine();
    if (pending == 0)
        ImGui::BeginDisabled();
    char lab[48];
    std::snprintf(lab, sizeof lab, "Apply (%d)", pending);
    if (ImGui::Button(lab))
        request_apply();
    ImGui::SameLine();
    if (ImGui::Button("Revert")) {
        for (Row& r : g.rows)
            r.dirty = false;
        for (Tex& t : g.tex)
            for (bool& d : t.dirty)
                d = false;
        set_status("pending changes dropped", false);
    }
    if (pending == 0)
        ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button("Reset all to launch")) {
        reset_all_launch();
        request_apply();
    }
    ImGui::SameLine();
    const ULONGLONG now = GetTickCount64();
    const bool armed = now - g.confirm_save < 3000;
    if (ImGui::Button(armed ? "Click again to save" : "Save to game ini")) {
        if (armed) {
            g.confirm_save = 0;
            queue(save_job);
        } else {
            g.confirm_save = now;
        }
    }
    help_marker("Writes the live values where the game reads them at startup: SystemSettings + texture groups "
                "(ChaosSystemSettings.ini), every config class (SaveConfig) and the ChaosEngine.ini keys.");

    ImGui::SetNextItemWidth(220.0f);
    ImGui::Combo("##preset", &g.preset, kPresets, IM_ARRAYSIZE(kPresets));
    ImGui::SameLine();
    if (ImGui::Button("Apply preset"))
        apply_preset(g.preset);

    // profiles
    if (now - g.profiles_at > 2000) {
        g.profiles = perf_profiles();
        g.profiles_at = now;
    }
    const std::string autoload = perf_autoload_name();
    ImGui::SetNextItemWidth(160.0f);
    const char* cur = g.profile_sel >= 0 && g.profile_sel < static_cast<int>(g.profiles.size())
                          ? g.profiles[static_cast<size_t>(g.profile_sel)].c_str()
                          : "(profile)";
    if (ImGui::BeginCombo("##prof", cur)) {
        for (int i = 0; i < static_cast<int>(g.profiles.size()); ++i) {
            const std::string& n = g.profiles[static_cast<size_t>(i)];
            if (ImGui::Selectable((n + (n == autoload ? "  [autoload]" : "")).c_str(), i == g.profile_sel)) {
                g.profile_sel = i;
                std::snprintf(g.profile_name, sizeof g.profile_name, "%s", n.c_str());
            }
        }
        ImGui::EndCombo();
    }
    ImGui::SameLine();
    const bool have_sel = g.profile_sel >= 0 && g.profile_sel < static_cast<int>(g.profiles.size());
    if (!have_sel)
        ImGui::BeginDisabled();
    if (ImGui::Button("Load"))
        load_profile(g.profiles[static_cast<size_t>(g.profile_sel)]);
    ImGui::SameLine();
    const bool del_armed = now - g.confirm_delete < 3000;
    if (ImGui::Button(del_armed ? "Confirm delete" : "Delete")) {
        if (del_armed) {
            perf_profile_delete(g.profiles[static_cast<size_t>(g.profile_sel)]);
            g.profile_sel = -1;
            g.profiles_at = 0;
            g.confirm_delete = 0;
        } else {
            g.confirm_delete = now;
        }
    }
    ImGui::SameLine();
    bool auto_on = have_sel && autoload == g.profiles[static_cast<size_t>(g.profile_sel)];
    if (ImGui::Checkbox("Autoload", &auto_on))
        perf_set_autoload(auto_on ? g.profiles[static_cast<size_t>(g.profile_sel)] : "");
    help_marker("Applied when the mod loads (game start, mod reload).");
    if (!have_sel)
        ImGui::EndDisabled();
    ImGui::SetNextItemWidth(160.0f);
    ImGui::InputTextWithHint("##pname", "profile name", g.profile_name, sizeof g.profile_name);
    ImGui::SameLine();
    if (ImGui::Button("Save profile"))
        save_profile(g.profile_name);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(220.0f);
    ImGui::InputTextWithHint("##import", "import any .ini (full path)", g.import_path, sizeof g.import_path);
    ImGui::SameLine();
    if (ImGui::Button("Import"))
        load_profile(g.import_path);
    help_marker("Reads a profile or a UE3 ini: [SystemSettings] (TEXTUREGROUP_* too), [TextureStreaming], "
                "[Engine.Engine] and every other section a setting here is saved under.");

    ImGui::SetNextItemWidth(-FLT_MIN);
    ImGui::InputTextWithHint("##search", "search every setting (name, section, description)", g.search,
                             sizeof g.search);
}

} // namespace

void perf_content()
{
    if (!g.ready) {
        std::string why;
        g.ready = perf_backend_init(&why);
        g.why = why;
        if (!g.ready) {
            ImGui::TextColored(kRed, "Performance panel unavailable:\n%s", why.c_str());
            return;
        }
    } else {
        perf_backend_init(nullptr); // picks up the config classes once the engine is there
    }
    sync_from_game();
    header();
    if (!g.why.empty())
        ImGui::TextColored(kRed, "%s", g.why.c_str());
    ImGui::Separator();

    if (g.search[0]) {
        ImGui::BeginChild("##results");
        item_groups(PerfTab::Count, g.search);
        content_overrides();
        ImGui::EndChild();
    } else if (ImGui::BeginTabBar("##perftabs", ImGuiTabBarFlags_FittingPolicyScroll)) {
        for (int t = 0; t < static_cast<int>(PerfTab::Count); ++t) {
            const PerfTab tab = static_cast<PerfTab>(t);
            if (ImGui::BeginTabItem(perf_tab_name(tab))) {
                ImGui::BeginChild("##tab");
                if (tab == PerfTab::Textures)
                    texture_groups();
                if (tab == PerfTab::Frame)
                    frame_extras();
                if (tab == PerfTab::Engine)
                    engine_extras();
                item_groups(tab, nullptr);
                ImGui::EndChild();
                ImGui::EndTabItem();
            }
        }
        if (ImGui::BeginTabItem("Content overrides")) {
            ImGui::BeginChild("##tab");
            content_overrides();
            ImGui::EndChild();
            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();
    }

    if (g.apply_requested && !g.job_queued) {
        g.apply_requested = false;
        g.job_queued = true;
        queue(apply_job);
    }
}

namespace {

int on_perf_key(void*)
{
    g_perf_open.store(!g_perf_open.load(std::memory_order_relaxed), std::memory_order_release);
    return 1;
}

void on_perf_cmd(void*, void*, const char* rest, char* reply, size_t cap)
{
    try {
        std::string r = rest ? rest : "";
        std::string out;
        if (r.empty()) {
            g_perf_open.store(!g_perf_open.load(), std::memory_order_release);
            out = g_perf_open.load() ? "Performance panel open (F7)" : "Performance panel closed";
        } else {
            out = "perf: no arguments; F7 toggles the panel. Use 'scale' for scripted changes.";
        }
        std::snprintf(reply, cap, "%s", out.c_str());
    } catch (...) {
        if (cap)
            reply[0] = '\0';
    }
}

// The autoload profile, once the engine (and its settings) are there.
int g_autoload_tries = 0;
void autoload_job(void*)
{
    try {
        if (!g_api->engine() || !g_api->local_player()) {
            if (++g_autoload_tries < 20000)
                g_api->queue(g_mod, autoload_job, nullptr);
            return;
        }
        const std::string name = perf_autoload_name();
        if (name.empty())
            return;
        std::string why;
        if (!perf_backend_init(&why))
            return;
        sync_from_game();
        perf_overrides_init();
        load_profile(name);
        g.apply_requested = false;
        apply_job(nullptr);
        logf("perf: autoload %s: %s", name.c_str(), g.status.c_str());
    } catch (...) {
    }
}

} // namespace

bool perf_register()
{
    g_key_id = g_api->on_key(g_mod, "F7", on_perf_key, nullptr, 0);
    const bool cmd = g_api->command(g_mod, "perf", on_perf_cmd, nullptr, "toggle the Performance panel (F7)") != 0;
    if (!perf_autoload_name().empty())
        g_api->queue(g_mod, autoload_job, nullptr);
    return g_key_id != 0 && cmd;
}
