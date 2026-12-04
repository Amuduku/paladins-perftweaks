// Every performance knob the game has, as one catalog (see perf_backend.cpp for where
// each source comes from). Game thread only; writes never run inside an overlay frame.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

enum class PerfSrc {
    Sys,    // GSystemSettings field, applied through ApplyNewSettings (live)
    Global, // a static engine global (live, direct write)
    Stream, // a texture streaming manager member (live, direct write)
    Prop,   // a config UProperty on live engine objects (live, every instance + defaults)
    Ini,    // read once at startup from ChaosEngine.ini (next launch)
};

enum class PerfTab { Rendering, Shadows, Detail, Textures, Frame, Engine, Effects, Startup, Other, Count };
const char* perf_tab_name(PerfTab t);

struct PerfItem {
    PerfSrc src;
    PerfTab tab;
    std::string key;   // stable profile key, e.g. "sys:Bloom", "prop:Engine.Engine.MeshLODRange"
    std::string label; // what the row shows
    std::string group; // sub-heading inside the tab (class or ini section)
    std::string desc;
    uint32_t type;     // kScaleBool / kScaleInt / kScaleFloat
    uint32_t off = 0;  // Sys: data offset; Stream: member offset; Prop: property offset
    uint32_t mask = 0; // Prop bools: the bit
    uint8_t width = 4; // bytes in memory (ByteProperty: 1)
    uintptr_t rva = 0; // Global
    int stream_obj = 0;  // Stream: 0 texture manager, 1 collection
    int prop_class = -1; // Prop: index into the class table
    std::string ini_section, ini_key; // persisted there (Ini, and Global/Stream with a key)
    bool blocked = false;
    bool startup = false; // only read when the game starts
    bool has_range = false;
    float lo = 0.0f, hi = 0.0f;
};

bool perf_backend_init(std::string* why);
const std::vector<PerfItem>& perf_items();
int perf_find(const std::string& key);

// Current value bits; false when the owner object is not there (e.g. no map loaded).
bool perf_read(const PerfItem& it, uint32_t* bits);

struct PerfEdit {
    int item;
    uint32_t bits;
};
// Applies a batch: Sys words in one ApplyNewSettings (with tex_changes), the rest
// written directly. Returns "" or what failed.
std::string perf_write(const std::vector<PerfEdit>& edits, const std::vector<std::pair<uint32_t, uint32_t>>& tex_changes);

// Everything persisted for the next launch: SystemSettings + texture groups
// (SaveToIni), SaveConfig on every config class, ChaosEngine.ini keys (GConfig) + flush.
std::string perf_save_all();
// Exec command through the local PlayerController (ConsoleCommand). Its reply.
std::string perf_exec(const char* cmd);

// Instances of the config classes are looked up again (map change, new pawn).
void perf_refresh_objects();
// "Engine.GameEngine (2 objects)" style summary per config class.
std::string perf_objects_summary();

// Profiles: <mod>\perf\<name>.ini.
std::vector<std::string> perf_profiles();
std::string perf_profile_dir();
std::string perf_autoload_name(); // "" when none
void perf_set_autoload(const std::string& name);

struct PerfProfileData {
    std::vector<std::pair<std::string, std::string>> values; // key -> text value
};
std::string perf_profile_write(const std::string& name, const PerfProfileData& d);
// Reads a profile, or any UE3 ini: [SystemSettings] keys (TEXTUREGROUP_*=(...) too).
bool perf_profile_read(const std::string& path_or_name, PerfProfileData* d, std::string* err);
bool perf_profile_delete(const std::string& name);

// Text <-> bits for an item.
std::string perf_format(const PerfItem& it, uint32_t bits);
bool perf_parse(const PerfItem& it, const std::string& text, uint32_t* bits);
