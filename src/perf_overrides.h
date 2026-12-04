// Content overrides: values baked into the game's content (component, light, particle,
// asset and movie properties) forced on every live object of a class, including ones
// spawned later. Game thread only.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

struct PerfOverride {
    std::string cls;   // "Engine.SkeletalMeshComponent"
    std::string prop;
    std::string group; // UI heading
    std::string desc;
    uint32_t type = 0; // kScaleBool / kScaleInt / kScaleFloat
    bool reattach = false; // the flag is captured at attach: ForceUpdate after writing
    bool has_range = false;
    float lo = 0, hi = 0;
    // runtime
    bool resolved = false;
    bool enabled = false;
    uint32_t value = 0;
    int applied = 0; // objects currently overridden
};

// Resolves the class/property table (once the engine is attached).
bool perf_overrides_init();
std::vector<PerfOverride>& perf_overrides();
// Enables / changes / disables one override; disabling restores every object it changed.
void perf_override_set(int i, bool enabled, uint32_t value);
// One slice of the sweep; queues itself for the next pump while anything is enabled.
void perf_overrides_kick();
std::string perf_overrides_status();
