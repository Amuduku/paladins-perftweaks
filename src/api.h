// Shared plumbing of the perftweaks native module: the host API table, the module
// handle, the log helper and the structured-exception guard.
#pragma once

#include <tempest_api.h>

#include <cstdint>

extern const TempestApi* g_api;
extern TempestMod* g_mod;

// Logs one line as this mod (the runtime prefixes the mod id). Safe before init.
void logf(const char* fmt, ...);

// Runs fn(ctx) under __try. Returns false and the exception code in *code when
// it faults. fn must not hold C++ objects whose destructors matter on a fault.
bool seh_call(void (*fn)(void*), void* ctx, uint32_t* code);
