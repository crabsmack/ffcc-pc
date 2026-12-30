/* port/mods/ffcc_mod.h: the native mod API, version 1 (docs/MODDING.md is the guide).
 *
 * A plugin is a DLL in a mod's own folder, named by the mod's mod.toml (`plugin = "sample.dll"`),
 * loaded at start only when mods are on (FFCC_MODS / play's mods folder), in the mods' load order.
 * It exports two functions (the macros below declare them):
 *
 *     FFCC_MOD_DEFINE_VERSION()                              ffcc_mod_api_version(): this header's
 *                                                            FFCC_MOD_API_VERSION; a plugin built
 *                                                            against another version is refused
 *     FFCC_MOD_EXPORT int ffcc_mod_init(const FfccModApi* api, FfccMod* mod)
 *                                                            registers what the mod does; 0 = ok,
 *                                                            anything else refuses the run (exit 7)
 *
 * Plain C, no C++ types across the boundary: any compiler that targets the port's platform ABI
 * (x86_64 Windows: clang, MSVC, MinGW) builds a plugin from this one header; nothing else of the
 * port is needed. Plugins are native code run at the user's own risk: no sandbox.
 *
 * What a plugin can do (each registration only inside ffcc_mod_init):
 *   - sim callbacks (on_frame): before and after every sim step (one VI field of the game, the
 *     port_sim_step), with every game thread parked: read and change game state there;
 *   - a present callback (on_present): at each present, draw an overlay (draw_rect, draw_text);
 *     presentation only, never game state;
 *   - script builtins (add_builtin): a CFlat system function in the reserved index range below, which
 *     an edited script declares and calls (tools/p7/cfa.py); it runs on the game's thread, inside the
 *     sim, like a sim callback;
 *   - files (add_file, add_file_from): a disc path replaced or added, as a mod's loose files are (its
 *     own files win over its folder's loose files of the same path; a later mod wins over both);
 *   - state (add_state): bytes the plugin keeps between sim steps, registered as a section of the
 *     snapshot table, so rollback, replays and the session digest include them.
 *
 * The determinism contract (the plugin's side; the perturbed probe catches a break of the first):
 *   1. Everything a sim callback or builtin keeps from one step to the next lives in add_state memory.
 *      Statics, heap and globals of the plugin are not saved: after a rollback they would be wrong.
 *   2. Sim code reads only the game, its own state and the FfccFrame it is given: no clock, no files,
 *      no threads, no host input, no random numbers but from its state.
 *   3. State sections hold plain data (no pointers: the portable digest reads host addresses as 0).
 *   4. A present callback may keep anything, but never writes game or state memory.
 * Comparison runs (a trace or load reference: the corpus, the lockstep checks) refuse plugins (exit 7)
 * unless FFCC_MODS_COMPARE=1 (the mod tests' own runs).
 */
#ifndef FFCC_MOD_H
#define FFCC_MOD_H

#include <stdint.h>

#define FFCC_MOD_API_VERSION 1u

#ifdef _WIN32
#define FFCC_MOD_EXPORT __declspec(dllexport)
#else
#define FFCC_MOD_EXPORT __attribute__((visibility("default")))
#endif

#ifdef __cplusplus
#define FFCC_MOD_EXTERN_C extern "C"
#else
#define FFCC_MOD_EXTERN_C
#endif

/* The reserved CFlat system-function indices (a script's FUNC declaration: INFO kind 1, its index one
 * of these): FFCC_MOD_BUILTIN(0) = -16384 down to FFCC_MOD_BUILTIN(255) = -16639. The game's own system
 * functions use -1..-253 (src/cflat_r2system.cpp). Two plugins asking for one index refuse the run. */
#define FFCC_MOD_BUILTIN_BASE (-16384)
#define FFCC_MOD_BUILTIN_COUNT 256
#define FFCC_MOD_BUILTIN(n) (FFCC_MOD_BUILTIN_BASE - (int32_t)(n))

/* results */
#define FFCC_MOD_OK 0
#define FFCC_MOD_E_CONTEXT (-1) /* not allowed here (a registration after init, game state outside the sim) */
#define FFCC_MOD_E_ARG (-2)     /* a bad argument (an index outside the range, an empty name, size 0) */
#define FFCC_MOD_E_TAKEN (-3)   /* the index or state name is another registration's */
#define FFCC_MOD_E_ABSENT (-4)  /* no such player (not in the party now) */

/* on_frame phases */
#define FFCC_FRAME_PRE 0u  /* the step's inputs applied, the game about to run */
#define FFCC_FRAME_POST 1u /* the game ran the step and parked at the next boundary */

/* player_get / player_set fields (the party member's CCaravanWork) */
#define FFCC_PLAYER_HP 0u
#define FFCC_PLAYER_MAXHP 1u
#define FFCC_PLAYER_GIL 2u

typedef struct FfccMod FfccMod; /* opaque: which mod a call is for */

typedef struct FfccFrame {
    uint32_t field; /* the sim step's VI field (the boundary its inputs are applied at) */
    uint32_t phase; /* FFCC_FRAME_PRE or FFCC_FRAME_POST */
} FfccFrame;

typedef struct FfccPresent {
    uint32_t field; /* the VI field presented (presentation only: never feed it back into the sim) */
    float width;    /* the window's drawable size in pixels */
    float height;
} FfccPresent;

typedef void (*FfccFrameFn)(void* user, const FfccFrame* frame);
typedef void (*FfccPresentFn)(void* user, const FfccPresent* present);
/* a builtin: the script's arguments (32-bit words: ints as they are, floats as their bits), the value
 * the call returns to the script */
typedef int32_t (*FfccBuiltinFn)(void* user, const int32_t* args, int32_t argc);

typedef struct FfccModApi {
    uint32_t version; /* FFCC_MOD_API_VERSION of the port */
    uint32_t size;    /* sizeof(FfccModApi) of the port: later versions only append members */

    /* registration (inside ffcc_mod_init only; FFCC_MOD_OK or an FFCC_MOD_E_* code) */
    int (*on_frame)(FfccMod* mod, uint32_t phase, FfccFrameFn fn, void* user);
    int (*on_present)(FfccMod* mod, FfccPresentFn fn, void* user);
    int (*add_builtin)(FfccMod* mod, int32_t index, FfccBuiltinFn fn, void* user);
    /* disc_path as the game opens it ("dvd/cft/param.cfd"); data copied */
    int (*add_file)(FfccMod* mod, const char* disc_path, const void* data, uint32_t size);
    /* a file of the mod's folder (relative to it, e.g. "data/param.cfd"), read when the game reads */
    int (*add_file_from)(FfccMod* mod, const char* disc_path, const char* path_in_mod);
    /* a state section "mod:<mod>.<name>": `size` bytes at `data`, valid for the process's life */
    int (*add_state)(FfccMod* mod, const char* name, void* data, uint32_t size);

    /* any time */
    void (*log)(FfccMod* mod, const char* text);                     /* stderr, "[mod NAME] text" */
    void (*set_status)(FfccMod* mod, const char* key, int64_t value); /* status "mod_NAME_KEY" */

    /* game state: inside sim callbacks and builtins only */
    int (*player_get)(int32_t player, uint32_t what, int32_t* out); /* player 0-3 */
    int (*player_set)(int32_t player, uint32_t what, int32_t value);
    /* game memory by GameCube address (MEM1, 0x80000000-0x817FFFFF): the host pointer, or NULL outside
     * MEM1 or outside the sim. The game's objects there are in host byte order at the GameCube layout. */
    void* (*gc_ptr)(uint32_t gc_address, uint32_t size);

    /* drawing: inside present callbacks only (pixels, the window's top left at 0,0; rgba 0xRRGGBBAA) */
    void (*draw_rect)(float x, float y, float w, float h, uint32_t rgba);
    void (*draw_text)(float x, float y, uint32_t rgba, const char* text);
} FfccModApi;

#define FFCC_MOD_DEFINE_VERSION()                                                                        \
    FFCC_MOD_EXTERN_C FFCC_MOD_EXPORT uint32_t ffcc_mod_api_version(void) { return FFCC_MOD_API_VERSION; }

typedef uint32_t (*FfccModVersionFn)(void);
typedef int (*FfccModInitFn)(const FfccModApi* api, FfccMod* mod);

#endif /* FFCC_MOD_H */
