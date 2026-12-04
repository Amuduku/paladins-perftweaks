// The Performance panel: every engine system setting and texture group, live.
// Drawn by host.cpp (ImGui gate, fault guards and stack recovery).
#pragma once

#include <atomic>

// The window toggle (F7, or the "perf" command). Window thread flips it.
extern std::atomic<bool> g_perf_open;

// The toggle key, the "perf" command, and the autoload profile (queued).
bool perf_register();

// The window body; host.cpp owns Begin/End. Game thread, inside an overlay frame:
// it never applies settings itself, it queues the apply for the next pump.
void perf_content();
