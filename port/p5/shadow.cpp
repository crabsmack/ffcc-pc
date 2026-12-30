// port/p5/shadow.cpp: see shadow.h.
#include "shadow.h"

#include <aurora/framebuffer_scale.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "../options.h"
#include "../status.h"

namespace {

bool g_configured = false;

std::string size_text(uint32_t w, uint32_t h) {
    char t[32];
    std::snprintf(t, sizeof t, "%ux%u", w, h);
    return t;
}

}  // namespace

namespace ffcc::p5 {

void shadow_configure() {
    const std::string& v = ffcc::options::get("shadow_resolution");
    uint32_t scale = 1;                      // game: the 480x480 the game asks for
    if (v == "auto") scale = 0;              // the EFB's scale when the pass opens
    else if (v != "game") scale = static_cast<uint32_t>(std::atoi(v.c_str()));   // "2x" -> 2
    if (scale > AURORA_FRAMEBUFFER_SCALE_MAX) scale = AURORA_FRAMEBUFFER_SCALE_MAX;
    const char* plant = std::getenv("FFCC_SHADOW_PLANT");
    const bool ignore = plant && !std::strcmp(plant, "ignore");
    aurora_set_framebuffer_scale(ignore ? 1u : scale);
    ffcc::status::set("shadow_resolution", v.c_str());
    ffcc::status::set("shadow_scale", static_cast<long long>(aurora_get_framebuffer_scale()));
    if (ignore) ffcc::status::set("shadow_plant", "ignore");
    g_configured = true;
}

void shadow_status() {
    if (!g_configured) return;
    AuroraFramebufferStats s{};
    aurora_get_framebuffer_stats(&s);
    ffcc::status::set("shadow_passes", static_cast<long long>(s.passes));
    ffcc::status::set("shadow_passes_scaled", static_cast<long long>(s.passes_scaled));
    ffcc::status::set("shadow_copies", static_cast<long long>(s.copies));
    ffcc::status::set("shadow_last_scale", static_cast<long long>(s.last_scale));
    ffcc::status::set("shadow_logical", size_text(s.last_logical_width, s.last_logical_height).c_str());
    ffcc::status::set("shadow_target", size_text(s.last_target_width, s.last_target_height).c_str());
    ffcc::status::set("shadow_copy", size_text(s.last_copy_width, s.last_copy_height).c_str());
    ffcc::status::set("shadow_copy_host", size_text(s.last_copy_host_width, s.last_copy_host_height).c_str());
}

}  // namespace ffcc::p5
