// port/p5/frame_rate_game.cpp: the high frame rate's reads of the game (frame_rate.h), compiled
// with the game's flags and headers (tools/port/build.py GAME_FLAG_PORT), linked only into ffcc.exe.
//   camera            CameraPcs.m_cameraMatrix at the end of a live frame (the view the frame drew
//                     with): the in-between frames move held objects with the interpolated camera
//   plant_calcmatrix  FFCC_FR_PLANT=calcmatrix only: the forbidden design (picture.md §3), each
//                     in-between frame re-runs CModel::CalcMatrix on the characters the game drew,
//                     whose spring bones draw from the shared RNG; the trace must diverge
#include "ffcc/cflat_runtime2.h"
#include "ffcc/chara.h"
#include "ffcc/gobject.h"
#include "ffcc/p_camera.h"
#include "ffcc/p_chara.h"

#include "frame_rate.h"

namespace {

void camera(float out[12]) {
    const float* m = &CameraPcs.m_cameraMatrix[0][0];
    for (int i = 0; i < 12; ++i) out[i] = m[i];
}

void plant_calcmatrix() {
    for (CGObject* o = CFlat.FindGObjFirst(); o; o = CFlat.FindGObjNext(o)) {
        if (o->m_weaponNodeFlagBits.m_unk20 == 0) continue;
        CCharaPcs::CHandle* h = o->m_charaModelHandle;
        if (h && h->m_model && h->m_model->m_data) h->m_model->CalcMatrix();
    }
}

const int g_registered = (ffcc::fr::register_game(&camera, &plant_calcmatrix), 1);

}  // namespace
