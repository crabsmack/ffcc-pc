// port/p5/lighting.cpp: see lighting.h.
#include "lighting.h"

#include <aurora/lighting.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "../options.h"
#include "../status.h"

namespace ffcc::p5 {

void lighting_configure() {
    const bool pixel = ffcc::options::get("lighting") == "pixel";
    const char* plant = std::getenv("FFCC_PLANT");
    const bool ignored = plant && !std::strcmp(plant, "lighting_ignored");
    if (ignored) ffcc::status::set("plant_lighting_ignored", 1LL);
    aurora_set_lighting(pixel && !ignored ? AURORA_LIGHTING_PIXEL : AURORA_LIGHTING_VERTEX);
    ffcc::status::set("lighting", aurora_get_lighting() == AURORA_LIGHTING_PIXEL ? "pixel" : "vertex");
}

void lighting_status() {
    AuroraLightingStats s{};
    aurora_get_lighting_stats(&s);
    ffcc::status::set("lighting_lit_shaders", static_cast<long long>(s.litShaders));
    ffcc::status::set("lighting_pixel_shaders", static_cast<long long>(s.pixelShaders));
    ffcc::status::set("lighting_fallback_shaders", static_cast<long long>(s.fallbackShaders));
    ffcc::status::set("gx_shaders", static_cast<long long>(s.shaders));
    char hex[24];
    std::snprintf(hex, sizeof hex, "%016llx", s.sourceSum);
    ffcc::status::set("gx_shader_sum", hex);
}

}  // namespace ffcc::p5
