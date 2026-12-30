// port/runtime/thp.cpp: what the title movie's player did, for the status JSON. The player is
// the decomp's THPSimple (game/patches/src/THPSimple.cpp.patch, TARGET_PC) on Aurora's decoders; it
// calls these hooks, the game never sees them.
//
// Status keys:
//   thp_need_memory        THPSimpleCalcNeedMemory's answer (G2: 1,018,016 for ffcc_op.thp)
//   thp_frames             movie frames decoded (THPSimpleDecode's video component)
//   thp_first_frame_row    the row whose frame decoded the first movie frame (runtime current_row)
//   thp_last_frame_row     ... and the last one
//   thp_last_frame         the movie frame number decoded last
//   thp_audio_frames       stereo samples of the movie mixed into the AI's buffers (MixAudio)
//   thp_init_tick, thp_first_frame_tick, thp_first_audio_tick: virtual time (ticks since boot) of
//                          CalcNeedMemory (the movie's init), the first decoded frame, the first mixed sample
//   thp_knob_mute          1 when FFCC_THP_MUTE=1 (the negative control: the movie mixed at volume 0)
#include <cstdlib>

#include "../sdk/port_sdk.h"
#include "../status.h"
#include "runtime.h"

namespace {
long long s_frames = 0;
long long s_audio = 0;
}  // namespace

extern "C" void port_thp_need_memory(long long bytes) {
    ffcc::status::set("thp_need_memory", bytes);
    ffcc::status::set("thp_init_tick", (long long)port_vtime_since_boot());
}

extern "C" void port_thp_frame(int frame) {
    const long long row = ffcc::runtime::current_row();
    if (s_frames++ == 0) {
        ffcc::status::set("thp_first_frame_row", row);
        ffcc::status::set("thp_first_frame_tick", (long long)port_vtime_since_boot());
    }
    ffcc::status::set("thp_frames", s_frames);
    ffcc::status::set("thp_last_frame_row", row);
    ffcc::status::set("thp_last_frame", (long long)frame);
}

// called from the AI DMA callback (an OSAlarm: interrupt context on the game's thread)
// (uint32_t: THPSimple.cpp's `unsigned long`, which the Linux mirror makes `int`; tools/port/clong_scan.py)
extern "C" void port_thp_audio(uint32_t frames) {
    if (s_audio == 0 && frames) ffcc::status::set("thp_first_audio_tick", (long long)port_vtime_since_boot());
    s_audio += (long long)frames;
    ffcc::status::set("thp_audio_frames", s_audio);
}

// the negative control: FFCC_THP_MUTE=1 mixes the movie's audio at volume 0 (MixAudio's VolumeTable
// entry), so tools/port/thp_check.py can show the movie span it scores is the movie's sound
extern "C" unsigned short port_thp_volume(unsigned short volume) {
    static const int mute = [] {
        const char* v = std::getenv("FFCC_THP_MUTE");
        const int m = (v && v[0] == '1') ? 1 : 0;
        if (m) ffcc::status::set("thp_knob_mute", 1LL);
        return m;
    }();
    return mute ? 0 : volume;
}
