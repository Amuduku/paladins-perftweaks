/* tempest_api.h - native (C/C++) mod API of paladins-scripting, version 1.
 *
 * A native mod is a DLL in <mod>/native/ that exports
 *
 *     TEMPEST_EXPORT int tempest_mod_init(const TempestApi *api, TempestMod *mod);
 *     TEMPEST_EXPORT void tempest_mod_shutdown(TempestMod *mod);   (optional)
 *
 * tempest_mod_init returns 0 on success; anything else unloads the module and drops
 * every registration it made. A module that needs a newer API checks api->version
 * (and api->size before reading a field added later) and returns non-zero.
 *
 * Threads: init, shutdown and every callback run on the game thread (the thread
 * running the host's pump), except key callbacks, which run on the window thread
 * like Lua key bindings. API functions must be called from those threads; log,
 * mod_id and mod_dir may be called from any thread. Every function may be called
 * from inside any callback, registrations and off() included.
 *
 * Strings are UTF-8 and NUL-terminated. Registration functions return an id > 0,
 * or 0 on failure (the reason is logged). Registrations live until off(), until the
 * module is disabled, or until the host shuts down; reloading the mod's Lua does not
 * drop them.
 *
 * Crash handling: a C++ exception leaving a callback is treated like a Lua error - it
 * is logged with its what(), the call counts as failed (a Lua function raises it) and
 * the module stays enabled. Catch your own exceptions anyway: MSVC assumes extern "C"
 * code does not throw, so state in your callers may be skipped. A hardware fault
 * (access violation, divide by zero, illegal instruction, misalignment, FP trap...)
 * is logged and disables the module (all its registrations removed, shutdown never
 * called); the game keeps running. Stack overflows and fail-fast still crash.
 *
 * See SPEC.md "Phase 6c - native mods".
 */
#ifndef TEMPEST_API_H
#define TEMPEST_API_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
#define TEMPEST_EXTERN_C extern "C"
#else
#define TEMPEST_EXTERN_C
#endif
#define TEMPEST_EXPORT TEMPEST_EXTERN_C __declspec(dllexport)

#define TEMPEST_API_VERSION 2u

#ifdef __cplusplus
extern "C" {
#endif

/* One loaded native module (opaque, owned by the runtime). */
typedef struct TempestMod TempestMod;

/* tempest_api.h value kinds for the Lua bridge. */
enum {
    TEMPEST_NIL = 0,
    TEMPEST_BOOL = 1,    /* b: 0 or 1 */
    TEMPEST_NUMBER = 2,  /* n */
    TEMPEST_STRING = 3,  /* s + len (bytes, may hold NULs); valid until the call returns */
    TEMPEST_POINTER = 4  /* p: Lua Object values arrive as their UObject*; a returned
                            pointer becomes an Object when it is a live object, else an
                            integer address */
};

typedef struct TempestValue {
    int32_t type; /* TEMPEST_NIL .. TEMPEST_POINTER */
    int32_t b;
    double n;
    const char *s;
    size_t len;
    void *p;
} TempestValue;

/* A reflected property (see field()). */
typedef struct TempestField {
    uint32_t offset;       /* UProperty::Offset */
    uint32_t element_size; /* UProperty::ElementSize */
    uint32_t array_dim;    /* UProperty::ArrayDim */
    uint32_t bit_mask;     /* BoolProperty bit, else 0 */
    uint64_t flags;        /* UProperty::PropertyFlags */
    char kind[16];         /* "int", "float", "byte", "bool", "name", "str", "object",
                              "class", "struct", "array", "map", or the lower-cased
                              property class name without "Property" */
} TempestField;

/* Key binding flags (on_key). */
#define TEMPEST_KEY_UP 1u     /* fire on release instead of press */
#define TEMPEST_KEY_REPEAT 2u /* also fire on auto-repeat presses */

/* Callbacks. `user` is the pointer given at registration. */
typedef void (*TempestEventFn)(void *user, void *object, void *function, void *params);
/* Return 0 to cancel the call (the original and later handlers do not run). */
typedef int (*TempestBeforeFn)(void *user, void *object, void *function, void *params);
/* Return 1 to swallow the key message. */
typedef int (*TempestKeyFn)(void *user);
/* Write the reply (UTF-8, NUL-terminated, at most reply_cap bytes incl. NUL) into
 * reply; it starts as "". pc is the PlayerController the command came from, or the
 * local player / NULL for the console window. */
typedef void (*TempestCommandFn)(void *user, void *pc, const char *rest, char *reply, size_t reply_cap);
typedef void (*TempestJobFn)(void *user);
typedef void (*TempestDrawFn)(void *user);
/* Called from Lua with nargs arguments; fill up to max_rets values (max_rets is 8)
 * and return how many, or return -1 to raise a Lua error (message: rets[0] when it
 * is a TEMPEST_STRING). Returned strings are copied before the function returns to
 * Lua, so a static or thread-local buffer is fine. */
typedef int (*TempestLuaFn)(void *user, const TempestValue *args, int nargs, TempestValue *rets, int max_rets);

typedef struct TempestApi {
    uint32_t version; /* TEMPEST_API_VERSION of the runtime */
    uint32_t size;    /* sizeof(TempestApi) of the runtime */

    /* -- module ------------------------------------------------------------- */
    /* Logs `text` as this mod (same log as tempest.log). */
    void (*log)(TempestMod *mod, const char *text);
    /* The mod id and the absolute mod folder (valid until shutdown returns). */
    const char *(*mod_id)(TempestMod *mod);
    const char *(*mod_dir)(TempestMod *mod);

    /* -- engine (NULL / 0 when the engine is not attached) ------------------ */
    /* tempest.find_object / find_class / engine / local_player. */
    void *(*find_object)(const char *full_name);
    void *(*find_class)(const char *path);
    void *(*engine)(void);
    void *(*local_player)(void);
    /* Writes the object's full name ("<Class> <path>") truncated to cap bytes incl.
     * NUL; returns the full length, or 0 when obj is not a live object. */
    size_t (*object_name)(void *obj, char *buf, size_t cap);
    /* Looks `name` up (case-insensitive, up the super chain) on a class or script
     * struct, or on an object's class. Returns 1 and fills *out, or 0. */
    int (*field)(void *class_or_object, const char *name, TempestField *out);
    /* Calls object.function (found by name up its class chain) through ProcessEvent
     * with params laid out as the UFunction expects. Like a Lua call, it bypasses
     * this host's own hooks. Returns 1 when called, 0 when the function does not
     * exist or ProcessEvent is unknown. */
    int (*call)(void *object, const char *function, void *params);

    /* -- events (same spec matching as tempest.on / tempest.before) --------- */
    uint32_t (*on)(TempestMod *mod, const char *spec, TempestEventFn fn, void *user);
    uint32_t (*before)(TempestMod *mod, const char *spec, TempestBeforeFn fn, void *user);
    /* Same combos and semantics as tempest.on_key; flags TEMPEST_KEY_*. */
    uint32_t (*on_key)(TempestMod *mod, const char *combo, TempestKeyFn fn, void *user, uint32_t flags);
    /* A console command (case-insensitive name), listed by tempest.commands(). */
    uint32_t (*command)(TempestMod *mod, const char *name, TempestCommandFn fn, void *user, const char *help);
    /* Runs fn once at the next pump. */
    uint32_t (*queue)(TempestMod *mod, TempestJobFn fn, void *user);
    /* Runs fn once per built overlay frame, after the Lua draw handlers. */
    uint32_t (*on_draw)(TempestMod *mod, TempestDrawFn fn, void *user);
    /* Exposes fn to Lua as tempest.native_mod(<mod id>).<name>(...). */
    uint32_t (*lua_function)(TempestMod *mod, const char *name, TempestLuaFn fn, void *user);
    /* Removes any registration of this module by id. Returns 1 if it existed. */
    int (*off)(TempestMod *mod, uint32_t id);

    /* -- drawing (only inside an on_draw callback; ignored elsewhere) ------- */
    /* Foreground draw list, like ui.fg. col is ImGui's packed ImU32 (IM_COL32:
     * 0xAABBGGRR). Coordinates in ui.screen() pixels. */
    void (*draw_line)(float x1, float y1, float x2, float y2, uint32_t col, float thickness);
    void (*draw_rect)(float x1, float y1, float x2, float y2, uint32_t col, float thickness);
    void (*draw_rect_filled)(float x1, float y1, float x2, float y2, uint32_t col);
    void (*draw_circle)(float x, float y, float radius, uint32_t col, float thickness);
    void (*draw_text)(float x, float y, uint32_t col, const char *text);
    /* ui.screen(): the back-buffer size, 0 x 0 without an overlay backend. */
    void (*screen_size)(float *w, float *h);

    /* -- Dear ImGui sharing ------------------------------------------------- */
    /* A module that links its own Dear ImGui of exactly imgui_version() may, inside
     * an on_draw callback, call ImGui::SetAllocatorFunctions(alloc, free, user) with
     * imgui_allocators() and ImGui::SetCurrentContext(imgui_context()) and then use
     * the whole ImGui API for that frame. */
    void *(*imgui_context)(void);
    const char *(*imgui_version)(void);
    void (*imgui_allocators)(void **alloc_func, void **free_func, void **user_data);

    /* ==== version 2 ========================================================
     * Everything below was appended in TEMPEST_API_VERSION 2; check
     * api->version >= 2 (or api->size) before reading these fields. All of
     * them are safe no-ops (NULL / 0 / -1) while the engine is not attached,
     * so a mod no longer needs its own GObjects/GNames decryption or its own
     * vtable patching. */

    /* -- objects & names ----------------------------------------------------- */
    /* Live object enumeration over GObjects. object_at returns NULL for freed
     * slots and out-of-range indices; indices are not stable across GC. */
    size_t (*object_count)(void);
    void *(*object_at)(size_t index);
    /* UObject::Class / UObject::Outer, or NULL when obj is not a live object
     * (or has no outer). */
    void *(*class_of)(void *obj);
    void *(*outer_of)(void *obj);
    /* 1 when obj is a live object whose class is `cls` or derives from it. */
    int (*is_a)(void *obj, void *cls);
    /* The object's own FName text ("TgPlayerController_0"), truncated to cap
     * bytes incl. NUL; returns the full length, or 0 when obj is not live. */
    size_t (*leaf_name)(void *obj, char *buf, size_t cap);
    /* GNames: the index of `text` (case-insensitive), or -1 when absent.
     * name_text writes entry `index` like leaf_name; returns 0 when the index
     * is out of range. */
    int32_t (*name_index)(const char *text);
    size_t (*name_text)(int32_t index, char *buf, size_t cap);
    /* The UFunction named `name` (case-insensitive), found up the class chain
     * of a class (or of an object's class), or NULL. */
    void *(*find_function)(void *class_or_object, const char *name);
    /* Like call(), but with an already-resolved UFunction: runs through the
     * same original-ProcessEvent trampoline, so this host's own hooks do not
     * fire. Returns 1 when called, 0 when object/function is bad or
     * ProcessEvent is unknown. */
    int (*call_function)(void *object, void *ufunction, void *params);

    /* -- hooks owned by the module ------------------------------------------ */
    /* hook_vtable replaces the pointer at vtable + slot_offset with detour and
     * stores the previous pointer in *original. hook_native detours the code
     * at `target` (an inline patch); *original becomes a callable pointer that
     * runs the original function. Both return a registration id > 0 (0 on
     * failure, the reason is logged) usable with off(). The hook is undone -
     * the slot / the original bytes restored - on off(), when the module is
     * disabled by a fault, when it is unloaded or reloaded, and when the host
     * shuts down or is ejected; always before the module's code is unmapped. */
    uint32_t (*hook_vtable)(TempestMod *mod, void *vtable, size_t slot_offset, void *detour, void **original);
    uint32_t (*hook_native)(TempestMod *mod, void *target, void *detour, void **original);
} TempestApi;

typedef int (*TempestModInitFn)(const TempestApi *api, TempestMod *mod);
typedef void (*TempestModShutdownFn)(TempestMod *mod);

#ifdef __cplusplus
}
#endif

#endif /* TEMPEST_API_H */
