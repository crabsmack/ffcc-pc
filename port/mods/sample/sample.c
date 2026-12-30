/* port/mods/sample/sample.c: the sample mod plugin (docs/MODDING.md "The sample").
 *
 * It uses every part of the API (port/mods/ffcc_mod.h):
 *   - a script builtin, sample_scale(x) = 2x, at FFCC_MOD_BUILTIN(0) (-16384): a script edited to call
 *     it (tools/p7/plugin_tests.py: the title's director, `treasure_get_flag_1 = sample_scale(1)`)
 *     runs exactly as the hand edit `= 2`;
 *   - sim callbacks: a step count before each step; after each step, every 64th, one gil to every
 *     player in the party (the "gil bonus": the trace's gil rows show it);
 *   - its state (the counts) registered as the P6 section "mod:<mod>.state", so rollback, the probe's
 *     replays and the session digest include it. Built with -DSAMPLE_UNREGISTERED it keeps the same
 *     state unregistered: the negative control the perturbed probe catches;
 *   - a present callback: a small overlay with the counts;
 *   - a file: dvd/sample/readme.txt added to the disc (in the mods digest).
 * No C runtime: it builds with -nostdlib (the build line in docs/MODDING.md).
 */
#include "ffcc_mod.h"

#ifdef _MSC_VER
/* without the C runtime (-nostdlib), the symbol MSVC-ABI compilers reference when a unit uses floats */
int _fltused = 0;
#endif

#define SAMPLE_SCALE FFCC_MOD_BUILTIN(0)
#define GIL_EVERY 64u

typedef struct SampleState {
    uint32_t steps;       /* sim steps begun (pre callbacks) */
    uint32_t credits;     /* gil credited, one per player per credit */
    uint32_t scale_calls; /* sample_scale calls */
} SampleState;

static const FfccModApi* g_api; /* set once in init: constant afterwards */
static FfccMod* g_mod;
static SampleState g_state;     /* sim state: lives where add_state says (contract 1) */

static const char kReadme[] = "The P7 sample mod: a builtin, a gil bonus, an overlay, this file.\n";

static void pre_step(void* user, const FfccFrame* frame) {
    SampleState* s = (SampleState*)user;
    (void)frame;
    s->steps++;
}

static void post_step(void* user, const FfccFrame* frame) {
    SampleState* s = (SampleState*)user;
    int32_t p, gil;
    (void)frame;
    if (s->steps % GIL_EVERY) return;
    for (p = 0; p < 4; ++p) {
        if (g_api->player_get(p, FFCC_PLAYER_GIL, &gil) != FFCC_MOD_OK) continue;
        g_api->player_set(p, FFCC_PLAYER_GIL, gil + 1);
        s->credits++;
    }
}

static int32_t sample_scale(void* user, const int32_t* args, int32_t argc) {
    SampleState* s = (SampleState*)user;
    s->scale_calls++;
    g_api->set_status(g_mod, "scale_calls", s->scale_calls);
    return argc >= 1 ? args[0] * 2 : 0;
}

/* "label N" into out (no C runtime) */
static char* put(char* out, const char* label, uint32_t n) {
    char digits[10];
    int k = 0;
    while (*label) *out++ = *label++;
    do {
        digits[k++] = (char)('0' + n % 10u);
        n /= 10u;
    } while (n);
    while (k) *out++ = digits[--k];
    return out;
}

static void present(void* user, const FfccPresent* p) {
    const SampleState* s = (const SampleState*)user; /* read only (contract 4) */
    char text[64];
    char* e = put(text, "sample mod: steps ", s->steps);
    e = put(e, ", gil +", s->credits);
    *e = 0;
    g_api->draw_rect(8.0f, p->height - 30.0f, 300.0f, 22.0f, 0x10204080u);
    g_api->draw_text(14.0f, p->height - 26.0f, 0xFFE696FFu, text);
}

FFCC_MOD_DEFINE_VERSION()

FFCC_MOD_EXTERN_C FFCC_MOD_EXPORT int ffcc_mod_init(const FfccModApi* api, FfccMod* mod) {
    int rc = 0;
    if (api->version != FFCC_MOD_API_VERSION || api->size < sizeof(FfccModApi)) return 1;
    g_api = api;
    g_mod = mod;
#ifndef SAMPLE_UNREGISTERED
    rc |= api->add_state(mod, "state", &g_state, sizeof g_state);
#endif
    rc |= api->on_frame(mod, FFCC_FRAME_PRE, &pre_step, &g_state);
    rc |= api->on_frame(mod, FFCC_FRAME_POST, &post_step, &g_state);
    rc |= api->add_builtin(mod, SAMPLE_SCALE, &sample_scale, &g_state);
    rc |= api->on_present(mod, &present, &g_state);
    rc |= api->add_file(mod, "dvd/sample/readme.txt", kReadme, sizeof kReadme - 1);
    api->log(mod, rc ? "a registration was refused" : "loaded");
    return rc ? 2 : 0;
}
