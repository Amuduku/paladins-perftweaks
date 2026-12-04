#include "api.h"
#include "host.h"
#include "perf_panel.h"
#include "scale.h"

#include <cstddef>
#include <cstdio>

namespace {

void on_draw(void*)
{
    host_draw(); // catches everything itself
}

// menu_open(): the Performance window is open (the Lua side holds ui.capture).
int lua_menu_open(void*, const TempestValue*, int, TempestValue* rets, int max_rets)
{
    if (max_rets < 1)
        return 0;
    bool open = false;
    try {
        open = host_menu_open();
    } catch (...) {
    }
    rets[0].type = TEMPEST_BOOL;
    rets[0].b = open ? 1 : 0;
    return 1;
}

} // namespace

TEMPEST_EXPORT int tempest_mod_init(const TempestApi* api, TempestMod* mod)
{
    try {
        if (!api)
            return 1;
        if (api->version < TEMPEST_API_VERSION || api->size < sizeof(TempestApi)) {
            if (api->size >= offsetof(TempestApi, log) + sizeof api->log && api->log) {
                char line[160];
                std::snprintf(line, sizeof line, "runtime API v%u size %u, need v%u size %u", api->version, api->size,
                              TEMPEST_API_VERSION, static_cast<unsigned>(sizeof(TempestApi)));
                api->log(mod, line);
            }
            return 1;
        }
        g_api = api;
        g_mod = mod;
        if (!g_api->lua_function(g_mod, "menu_open", lua_menu_open, nullptr)) {
            logf("lua function registration failed");
            return 1;
        }
        if (!scale_register())
            logf("scale command registration failed");
        if (!perf_register())
            logf("performance panel registration failed");
        if (!g_api->on_draw(g_mod, on_draw, nullptr)) {
            logf("on_draw registration failed");
            return 1;
        }
        logf("loaded");
        return 0;
    } catch (...) {
        return 1;
    }
}

TEMPEST_EXPORT void tempest_mod_shutdown(TempestMod*)
{
    try {
        host_shutdown();
    } catch (...) {
    }
}
