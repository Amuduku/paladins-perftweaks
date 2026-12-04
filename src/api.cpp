#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include "api.h"

#include <windows.h>

#include <cstdarg>
#include <cstdio>

const TempestApi* g_api = nullptr;
TempestMod* g_mod = nullptr;

void logf(const char* fmt, ...)
{
    if (!g_api || !g_mod)
        return;
    char buf[1000];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    char line[1024];
    std::snprintf(line, sizeof line, "%s", buf);
    g_api->log(g_mod, line);
}

static int record_fault(uint32_t* code, uint32_t value)
{
    if (code)
        *code = value;
    return EXCEPTION_EXECUTE_HANDLER;
}

bool seh_call(void (*fn)(void*), void* ctx, uint32_t* code)
{
    __try {
        fn(ctx);
        return true;
    } __except (record_fault(code, GetExceptionCode())) {
        return false;
    }
}
