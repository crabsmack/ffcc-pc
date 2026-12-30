// port/hud/texture.h: where the overlays' pictures become textures (width x height RGBA8 into `old` in place, or a new one): Aurora's
// ImGui, or in the launcher, which draws without Aurora, what it sets here (port/online/gbapreview.cpp).
#pragma once

#include <imgui.h>

#include <cstdint>

namespace ffcc::hud {

using TextureMaker = ImTextureID (*)(ImTextureID old, uint32_t width, uint32_t height, const void* rgba8);
void set_texture_maker(TextureMaker make);
ImTextureID update_texture(ImTextureID old, uint32_t width, uint32_t height, const void* rgba8);

}  // namespace ffcc::hud
