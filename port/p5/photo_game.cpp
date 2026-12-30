// port/p5/photo_game.cpp: photo mode's reads of the game (port/p5/photo.h), compiled with the game's
// flags and headers (tools/port/build.py GAME_FLAG_PORT), linked only into ffcc.exe. Read only.
//   camera  the view the frozen frame drew with (CCameraPcs's view matrix, world to view) and the
//           camera's look-at point: world up and the orbit's pivot in that view's space
#include "ffcc/p_camera.h"

#include "photo.h"

namespace {

void camera(float view[12], float target[3]) {
    Mtx v;
    CameraPcs.GetViewMatrix(v);
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 4; ++c) view[r * 4 + c] = v[r][c];
    target[0] = CameraPcs.m_target.x;
    target[1] = CameraPcs.m_target.y;
    target[2] = CameraPcs.m_target.z;
}

const int g_registered = (ffcc::photo::register_game(&camera), 1);

}  // namespace
