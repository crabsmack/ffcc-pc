// port/p5/ffwd_game.cpp: the fast-forward key's planted control (port/p5/ffwd.h, FFCC_FF_PLANT=rng),
// compiled with the game's flags and headers (tools/port/build.py GAME_FLAG_PORT), linked only into
// ffcc.exe. Nothing here runs unless the plant is on.
//   plant_rand  one more draw from the game's shared RNG (MSL rand's state, rand.c: the same step as
//               rand()), never given back: the state change a wrong fast-forward would make
#include "ffwd.h"

extern "C" unsigned int port_msl_rand_state(void);
extern "C" void port_msl_rand_restore(unsigned int state);

namespace {

void plant_rand() { port_msl_rand_restore(port_msl_rand_state() * 1103515245u + 12345u); }

const int g_registered = (ffcc::ffwd::register_game(&plant_rand), 1);

}  // namespace
